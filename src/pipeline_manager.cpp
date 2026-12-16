/*
 * 多路入口：检查配置，启动各路工作线程，join 后汇总各路完成状态。
 * Mosaic 模式还启动合成线程，各路发布画面快照，由合成线程统一编码输出。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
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
 * @brief 为一条配置创建字段齐全的初始失败状态。
 * @param config 对应 Pipeline 配置。
 * @return 所有计数为 0、success=false 的状态对象。
 */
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

/**
 * @brief 在 Pipeline 停止后复制其帧率、队列和 RGA 统计。
 * @param pipeline 已结束或不再变化的 Pipeline。
 * @param status 要更新的 Manager 状态槽。
 */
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

/** @brief 构造空 Manager；花括号初始化使 Mosaic 默认保持禁用/零值。 */
PipelineManager::PipelineManager()
    : mosaic_config_{}
{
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

    return mosaic_config_.enabled ? runMosaic() : runIndependent();
}

/**
 * @brief 为每条配置启动一个拥有独立输出的 StreamPipeline worker。
 *
 * 每个 lambda 内部构造自己的 Pipeline，因此 Decoder/RGA/RKNN/Encoder/Sink 资源
 * 完全隔离。statuses_ 预先 resize 后，每个线程只写自身 index，主线程 join
 * 所有 worker 后再读取汇总，避免 vector 扩容和同槽并发写。
 *
 * @return 全部 worker 成功时为 true。
 */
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
        // config 按值捕获，避免循环变量和 configs_ 后续变化影响线程。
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

/**
 * @brief 运行多路输入 + 单 MosaicCompositor 输出模式。
 *
 * compositor 先 init 并启动固定节拍合成线程，各 StreamPipeline 随后把 Overlay
 * latest snapshot 发布到自己的 index。输入 worker 全部 join 后通知 compositor
 * 停止并 join，确保其引用的对象和 snapshot 不会提前析构。
 *
 * @return 所有输入和合成输出均无失败时为 true。
 */
bool PipelineManager::runMosaic()
{
    std::vector<std::string> stream_names;
    stream_names.reserve(configs_.size());
    //校验配置
    for(const PipelineConfig& config : configs_)
    {
        if(!config.output_url.empty())
        {
            printf("Mosaic mode requires streams without independent outputs\n");
            return false;
        }
        stream_names.push_back(config.name);
    }
    //创建并初始化 compositor
    MosaicCompositor compositor(mosaic_config_, stream_names);
    if(!compositor.init())
        return false;

    //启动合成线程
    statuses_.clear();
    statuses_.resize(configs_.size());
    // compositor 是栈对象，但其生命周期覆盖 mosaic_worker 和所有 input worker。
    std::thread mosaic_worker(&MosaicCompositor::run, &compositor);
    std::vector<std::thread> workers;
    workers.reserve(configs_.size());

    printf(
        "PipelineManager starting %zu mosaic input streams\n",
        configs_.size());
    //启动 N 个输入 worker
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

/** @brief 返回 runAll 结束后稳定的状态数组引用。 */
const std::vector<PipelineStatus>& PipelineManager::statuses() const
{
    return statuses_;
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
