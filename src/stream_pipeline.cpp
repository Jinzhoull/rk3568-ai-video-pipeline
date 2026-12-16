/*
 * 一路视频的运行流程：生产帧，分别放入视频队列与 AI 队列。
 * AI 线程更新检测快照；run 所在线程消费视频，完成 Overlay、编码或 Mosaic 发布。
 */
#include "stream_pipeline.h"

#include <stdio.h>
#include <thread>
#include <cmath>

#include "mosaic_compositor.h"

namespace
{
const size_t kInferenceQueueCapacity = 1;
const int kReconnectDelayMs = 1000;

/** @brief 判断输出是否需要按输入真实 FPS 节拍发送，防止文件源突发推送。 */
bool isRealtimeOutput(const std::string& output_url)
{
    return output_url.compare(0, 7, "rtmp://") == 0 ||
           output_url.compare(0, 7, "rtsp://") == 0;
}

/** @brief 只有 RTMP 网络输出在本 Pipeline 内执行断线自动重连。 */
bool isRetryableRtmpOutput(const std::string& output_url)
{
    return output_url.compare(0, 7, "rtmp://") == 0;
}

/** @brief 判断输入是否为需要自动恢复的 RTSP 网络流。 */
bool isRtspInput(const std::string& input_url)
{
    return input_url.compare(0, 7, "rtsp://") == 0;
}
}

/**
 * @brief 建立并运行一条完整 Video/AI 异步 Pipeline。
 *
 * 初始化顺序：绑定配置并创建队列 → 打开 Camera 或 FFmpeg+MPP → 加载 RKNN →
 * 按模型 tensor 配置 RGA → 启动 decode producer 与 AI consumer → 当前线程作为
 * Video consumer 完成 Overlay/Encode/RTMP 或发布 Mosaic snapshot。
 *
 * @param config 本路输入、输出、模型和队列配置。
 * @param mosaic_compositor 非空时不独立编码，而把 Overlay 帧发布给 Mosaic。
 * @param mosaic_stream_index 本路在 Mosaic snapshot 数组中的固定位置。
 * @return 视频与 AI 至少各完成一帧且线程无失败时为 true。
 */
bool StreamPipeline::run(
    const PipelineConfig& config,
    MosaicCompositor* mosaic_compositor,
    size_t mosaic_stream_index)
{
    // 每个 worker 独占一个新建的 Pipeline，计数和同步状态在成员声明处初始化。
    config_ = config;
    benchmark_.start(config.name);
    mosaic_compositor_ = mosaic_compositor;
    mosaic_stream_index_ = mosaic_stream_index;
    next_sink_retry_time_ = std::chrono::steady_clock::now();

    // CLI 和配置文件入口已校验视频队列容量。AI 队列只保留最新一帧。
    frame_queue_.reset(
        new BoundedQueue<ManagedVideoFrame>(config_.queue_capacity));
    inference_queue_.reset(
        new BoundedQueue<ManagedVideoFrame>(kInferenceQueueCapacity));

    printf(
        "[%s] pipeline initializing, video_queue_capacity=%d, "
        "inference_queue_capacity=%zu, drop_policy=drop-oldest\n",
        name(),
        config_.queue_capacity,
        kInferenceQueueCapacity);

    // Camera 直接提供 NV12，无需 FFmpeg解封装、MPP解码；两种来源随后都在
    // decodeLoop 中生成相同的 ManagedVideoFrame 并汇合到双队列。
    const bool camera_input = config_.input_type == "camera";
    if(camera_input)
    {
        if(!camera_source_.open(config_.input_url, config_.camera_width,
                                config_.camera_height, config_.camera_fps, name()))
            return false;
    }
    else if(!decoder_.init())
        return false;
    else if(!source_.open(config_.input_url))
    {
        if(!isRtspInput(config_.input_url))
            return false;

        printf("[%s] RTSP disconnected at startup\n", name());
        if(!reconnectRtspInput())
            return false;
    }

    // 加载模型后才能确定 RGA 的目标尺寸。
    detector_.setBenchmarkName(config_.name);
    rga_processor_.setBenchmarkName(config_.name);
    if(!detector_.loadModel(config_.model_path, config_.labels_path))
        return false;
    if(!rga_processor_.init(detector_.inputWidth(), detector_.inputHeight()))
        return false;

    // decodeLoop 生产 NV12 帧，分别放入视频队列和 AI 队列。
    // inferenceLoop 消费 AI 队列，RGA 预处理、RKNN 推理并更新最新检测结果。
    bool failed = false;
    std::thread decode_thread(&StreamPipeline::decodeLoop, this);
    std::thread inference_thread(&StreamPipeline::inferenceLoop, this);

    // 主循环：当前线程作为 Video 消费者，完成 Overlay、编码或 Mosaic 发布。
    ManagedVideoFrame managed_frame;
    while(frame_queue_->waitPop(managed_frame))
    {
        if(!beginFrameConsumer())  // 重连时丢弃已出队的旧帧。
        {
            managed_frame = ManagedVideoFrame();
            continue;
        }

        // AI 线程失败后不再处理新帧，但仍需归还当前引用并退出重连屏障。
        failed = inference_failed_ || !processVideoFrame(managed_frame.frame());

        const bool reached_max_frames = config_.max_frames > 0 &&
            frame_count_ >= config_.max_frames;
        // 先释放消费者持有的 buffer 引用，再减少正在消费的线程计数。
        managed_frame = ManagedVideoFrame();
        endFrameConsumer();

        if(failed || reached_max_frames)
        {
            stop_requested_ = true;
            break;
        }
    }

    // 关队列、join 线程
    frame_queue_->close();
    inference_queue_->close();
    decode_thread.join();
    inference_thread.join();
    queue_stats_ = frame_queue_->stats();
    inference_queue_stats_ = inference_queue_->stats();

    sink_.close();

    if(mosaic_compositor_)
        mosaic_compositor_->invalidate(mosaic_stream_index_);

    benchmark_.dump();
    flockfile(stdout);
    printf("[profile-stream:%s] begin\n", name());
    rga_processor_.printProfilingStats();
    detector_.printProfilingStats();
    printLatencyStats("AI Pipeline total", ai_pipeline_stats_);
    printf("[profile-stream:%s] end\n", name());
    funlockfile(stdout);

    const bool pipeline_failed = failed || decode_failed_ ||
                                 inference_failed_ || frame_count_ == 0 ||
                                 inference_frame_count_ == 0;
    printf(
        "[%s] pipeline %s: decoded=%d processed=%d ai_inference=%d "
        "video_fps=%.3f ai_fps=%.3f video_dropped=%zu "
        "video_max_queue_depth=%zu ai_dropped=%zu "
        "ai_max_queue_depth=%zu rga_direct=%zu rga_copied=%zu "
        "overlay_frames=%zu overlay_detections=%zu "
        "ai_detections=%zu rtsp_reconnect_attempts=%zu "
        "rtsp_reconnect_successes=%zu rtmp_reconnect_attempts=%zu "
        "rtmp_reconnect_successes=%zu\n",
        name(),
        pipeline_failed ? "failed" : "completed",
        decoded_frame_count_,
        frame_count_,
        inference_frame_count_,
        videoOutputFps(),
        inferenceFps(),
        queue_stats_.dropped,
        queue_stats_.maximum_depth,
        inference_queue_stats_.dropped,
        inference_queue_stats_.maximum_depth,
        rga_processor_.directFrameCount(),
        rga_processor_.sourceCopyCount(),
        overlay_.renderedFrameCount(),
        overlay_.renderedDetectionCount(),
        inference_detection_count_,
        rtsp_reconnect_attempt_count_,
        rtsp_reconnect_success_count_,
        rtmp_reconnect_attempt_count_,
        rtmp_reconnect_success_count_);

    return !pipeline_failed;
}

/** @brief 返回成功输出或成功发布 Mosaic snapshot 的视频帧数。 */
int StreamPipeline::frameCount() const
{
    return frame_count_;
}

/** @brief 返回输入侧产生并尝试进入队列的 NV12 帧数。 */
int StreamPipeline::decodedFrameCount() const
{
    return decoded_frame_count_;
}

/** @brief 返回完整完成 RGA+RKNN+YOLO 后处理的帧数。 */
int StreamPipeline::inferenceFrameCount() const
{
    return inference_frame_count_;
}

/** @brief 返回 Video Queue 因满载 drop-oldest 的累计帧数。 */
size_t StreamPipeline::droppedFrameCount() const
{
    return queue_stats_.dropped;
}

/** @brief 返回 Video Queue 在本次运行中的最大深度。 */
size_t StreamPipeline::maximumQueueDepth() const
{
    return queue_stats_.maximum_depth;
}

/** @brief 返回容量 1 的 AI Queue 被新帧覆盖掉的旧帧数。 */
size_t StreamPipeline::inferenceDroppedFrameCount() const
{
    return inference_queue_stats_.dropped;
}

/** @brief 返回 AI Queue 最大深度，正常设计值不超过 1。 */
size_t StreamPipeline::inferenceMaximumQueueDepth() const
{
    return inference_queue_stats_.maximum_depth;
}

/** @brief 转发 RGA 直接 dma-buf 输入计数。 */
size_t StreamPipeline::directRgaFrameCount() const
{
    return rga_processor_.directFrameCount();
}

/** @brief 转发 RGA 兼容性复制路径计数。 */
size_t StreamPipeline::copiedRgaFrameCount() const
{
    return rga_processor_.sourceCopyCount();
}

/** @brief 用成功输出的真实时刻计算 Video FPS。 */
double StreamPipeline::videoOutputFps() const
{
    return calculateFps(
        frame_count_,
        first_video_output_time_,
        last_video_output_time_);
}

/** @brief 用完成推理的真实时刻计算独立 AI FPS。 */
double StreamPipeline::inferenceFps() const
{
    return calculateFps(
        inference_frame_count_,
        first_inference_time_,
        last_inference_time_);
}

/**
 * @brief 解码生产线程：持续取得 NV12 帧并送入 Video/AI 两条队列。
 *
 * Camera 路径调用 V4L2 readFrame；MP4/RTSP 路径执行 FFmpeg readPacket → MPP
 * sendPacket/getFrame。MPP 返回 BUFFER_FULL 时先排出已解码帧再重试原 packet，
 * 文件 EOF 时发送 EOS 排空 decoder。RTSP 错误进入 reconnect，不把网络暂时
 * 断开当作整个 Pipeline 的立即失败。
 */
void StreamPipeline::decodeLoop()
{
    // Camera 已输出 NV12，无需解码。
    if(config_.input_type == "camera")
    {
        while(!stop_requested_)
        {
            if(!queueCameraFrame(500))
            {
                if(!stop_requested_)
                    decode_failed_ = true;
                break;
            }
        }
        frame_queue_->close();
        inference_queue_->close();
        return;
    }

    // MP4 和 RTSP 共用解封装和解码路径。
    std::vector<uint8_t> packet_data;
    int64_t packet_pts = 0;
    int64_t packet_dts = 0;
    BenchmarkStats::Clock::time_point last_packet_time = BenchmarkStats::Clock::now();

    while(!stop_requested_)
    {
        if(!source_.readPacket(packet_data, packet_pts, packet_dts))
        {
            if(stop_requested_)
                break;

            if(source_.isRtsp())
            {
                printf("[%s] RTSP disconnected\n", name());
                if(reconnectRtspInput())
                    continue;

                if(!stop_requested_)
                    decode_failed_ = true;
                break;
            }

            if(!source_.eof())
                decode_failed_ = true;
            break;
        }

        // 记录相邻压缩包的到达间隔。
        benchmark_.add("input_packets");
        benchmark_.latency("input_interval_ms", last_packet_time);
        last_packet_time = BenchmarkStats::Clock::now();

        // MPP 输入队列满时先取走输出帧，再重试同一个包。
        while(!stop_requested_)
        {
            const DecoderSendStatus status = decoder_.sendPacket(
                packet_data.data(), packet_data.size(), packet_pts, packet_dts);
            if(status == DecoderSendStatus::Accepted)
                break;

            if(status == DecoderSendStatus::Failed)
            {
                benchmark_.add("decoder_send_error");
                decode_failed_ = true;
                break;
            }

            if(!queueDecodedFrames(10))
            {
                if(!stop_requested_)
                    decode_failed_ = true;
                break;
            }
        }

        if(stop_requested_ || decode_failed_)
            break;

        if(!queueDecodedFrames(2))
        {
            if(!stop_requested_)
                decode_failed_ = true;
            break;
        }
    }

    // 文件 EOF 有明确结束边界，可以发 EOS 并连续排空；RTSP 是长连接，断线
    // 不代表 EOS，而应重建 source/decoder。
    if(!stop_requested_ && !decode_failed_ && !source_.isRtsp() && source_.eof())
    {
        if(!decoder_.sendEos())
        {
            decode_failed_ = true;
        }
        else
        {
            int empty_poll_count = 0;
            while(!stop_requested_ && empty_poll_count < 100)
            {
                int decoded_before = decoded_frame_count_;
                if(!queueDecodedFrames(10))
                    break;

                if(decoded_frame_count_ == decoded_before)
                    ++empty_poll_count;
                else
                    empty_poll_count = 0;
            }
        }
    }

    frame_queue_->close();
    inference_queue_->close();
}

/**
 * @brief 从 CameraVideoSource 读取一帧，并为 Video/AI 队列各创建一个引用。
 * @param timeout_ms V4L2 poll 最大等待时间。
 * @return 未取到帧且仍在运行时继续轮询；引用或入队失败时返回 false。
 *
 * Camera readFrame 返回的初始 MppBuffer 引用属于这里。两个 ManagedVideoFrame
 * 各 inc_ref 后立即 put 初始引用，最终只由两个队列/消费者的析构负责回收。
 */
bool StreamPipeline::queueCameraFrame(int timeout_ms)
{
    VideoFrame frame = {};
    if(!camera_source_.readFrame(frame, timeout_ms))
        return !stop_requested_;
    ManagedVideoFrame video_frame(frame);
    ManagedVideoFrame inference_frame(frame);
    mpp_buffer_put(frame.buffer);  // 两个队列各持有一份引用，归还采集时的初始引用。
    if(!video_frame.valid() || !inference_frame.valid())
        return false;
    ++decoded_frame_count_;
    return frame_queue_->push(std::move(video_frame)) &&
           inference_queue_->push(std::move(inference_frame));
}

/**
 * @brief RTSP 断线后循环重开输入，并重建 MPP decoder 的参考状态。
 *
 * 先 close source 并进入 generation 屏障；每次尝试间隔一秒。新流若分辨率变化，
 * 当前 Encoder/RGA/Overlay 不支持动态重配，因此明确失败。成功 open 后必须
 * decoder.reset，清掉旧 SPS/PPS、parser 缓存和 H.264 reference frames。
 *
 * @return 重连并退出屏障时为 true；停止请求或不可恢复错误为 false。
 */
bool StreamPipeline::reconnectRtspInput()
{
    source_.close();
    beginInputReconnect();

    while(!stop_requested_)
    {
        ++rtsp_reconnect_attempt_count_;
        printf(
            "[%s] RTSP reconnect attempt=%zu\n",
            name(),
            rtsp_reconnect_attempt_count_);
        std::this_thread::sleep_for(std::chrono::milliseconds(kReconnectDelayMs));
        if(stop_requested_)
        {
            endInputReconnect();
            return false;
        }

        if(!source_.open(config_.input_url))
            continue;

        if(output_initialized_ &&
           (source_.width() != output_width_ ||
            source_.height() != output_height_))
        {
            printf(
                "[%s] RTSP reconnect format changed: %dx%d -> %dx%d; "
                "dynamic output reconfiguration is unsupported\n",
                name(),
                output_width_,
                output_height_,
                source_.width(),
                source_.height());
            source_.close();
            endInputReconnect();
            return false;
        }

        if(!decoder_.reset())
        {
            printf("[%s] MPP decoder reset failed during RTSP reconnect\n", name());
            source_.close();
            endInputReconnect();
            return false;
        }

        ++rtsp_reconnect_success_count_;
        printf("[%s] RTSP reconnected\n", name());
        endInputReconnect();
        return true;
    }

    endInputReconnect();
    return false;
}

/**
 * @brief 建立输入代际边界，等待所有旧帧消费者退出并清理历史状态。
 *
 * 步骤：标记 reconnecting → generation++ → clear 双队列 → 等待活动消费者归零 →
 * 清 Detection snapshot → 使 Mosaic tile 失效。这样旧画面/检测框不能跨越重连，
 * decoder.reset 时也没有 Video/AI 线程仍读取其 reference buffer。
 */
void StreamPipeline::beginInputReconnect()
{
    std::unique_lock<std::mutex> reconnect_lock(reconnect_mutex_);
    input_reconnecting_ = true;
    ++input_generation_;
    frame_queue_->clear();
    inference_queue_->clear();

    reconnect_condition_.wait(reconnect_lock, [this]()
    {
        return active_frame_consumers_ == 0;
    });

    std::lock_guard<std::mutex> lock(detection_mutex_);
    latest_detection_ = DetectionSnapshot{};

    if(mosaic_compositor_)
        mosaic_compositor_->invalidate(mosaic_stream_index_);
}

/** @brief 清除重连标志，允许消费者处理新帧。 */
void StreamPipeline::endInputReconnect()
{
    std::lock_guard<std::mutex> lock(reconnect_mutex_);
    input_reconnecting_ = false;
}

/**
 * @brief 消费帧之前调用 计数加一。
 * @return 正在重连返回false，否则返回true。
 */
bool StreamPipeline::beginFrameConsumer()
{
    std::lock_guard<std::mutex> lock(reconnect_mutex_);
    if(input_reconnecting_)
        return false;

    ++active_frame_consumers_;
    return true;
}

/** @brief 消费帧之后调用，计数减一，并通知可能等待计数归零的重连线程。 */
void StreamPipeline::endFrameConsumer()
{
    std::lock_guard<std::mutex> lock(reconnect_mutex_);
    // 只有重连线程等待消费者全部退出。
    --active_frame_consumers_;
    if(active_frame_consumers_ == 0)
        reconnect_condition_.notify_one();
}

/**
 * @brief AI 消费线程：取最新帧，执行 RGA/RKNN，并发布 Detection snapshot。
 *
 * waitPop 的队列容量为 1；推理期间到来的多个帧只保留最新一个。成功结果在
 * detection_mutex_ 下整体替换旧 vector，Video 线程随后可在多帧上复用它。
 * input_generation 在处理前后必须一致，否则该结果属于重连前图像，直接丢弃，
 * 防止历史框覆盖新连接画面。
 */
void StreamPipeline::inferenceLoop()
{
    ManagedVideoFrame managed_frame;
    while(inference_queue_->waitPop(managed_frame))
    {
        if(stop_requested_ || !beginFrameConsumer())
        {
            managed_frame = ManagedVideoFrame();
            if(stop_requested_)
                break;
            continue;
        }

        const VideoFrame& frame = managed_frame.frame();
        // 记录本帧所属输入代；RGA/RKNN 耗时期间 RTSP 可能开始重连。
        const uint64_t input_generation = input_generation_.load();
        const std::chrono::steady_clock::time_point pipeline_start =
            std::chrono::steady_clock::now();
        benchmark_.add("ai_pop");
        uint8_t* rgb_data = nullptr;
        size_t rgb_size = 0;
        const bool preprocessed = rga_processor_.process(frame, rgb_data, rgb_size);
        benchmark_.latency("preprocess_ms", pipeline_start);

        std::vector<Detection> detections;
        const auto inference_start = BenchmarkStats::Clock::now();
        const bool success = preprocessed && detector_.inference(
            rgb_data, rgb_size, frame.width, frame.height, detections);
        if(success)
        {
            benchmark_.latency("inference_postprocess_ms", inference_start);
            benchmark_.latency("ai_total_ms", pipeline_start);
            benchmark_.add("ai_completed");
            //检测结果统计与合法性检查
            for(const Detection& detection : detections)
            {
                if(detection.label == "person") benchmark_.add("person");
                if(detection.label == "car") benchmark_.add("car");
                if(!std::isfinite(detection.x1) || !std::isfinite(detection.y1) ||
                   !std::isfinite(detection.x2) || !std::isfinite(detection.y2) ||
                   detection.x1 < 0 || detection.y1 < 0 ||
                   detection.x2 >= frame.width || detection.y2 >= frame.height)
                    benchmark_.add("invalid_detection");
            }
            ai_pipeline_stats_.add(
                std::chrono::steady_clock::now() - pipeline_start);

            ++inference_frame_count_;
            inference_detection_count_ += detections.size();
            const std::chrono::steady_clock::time_point now =
                std::chrono::steady_clock::now();
            if(inference_frame_count_ == 1)
                first_inference_time_ = now;
            last_inference_time_ = now;

            printDetections(detections, frame.pts, inference_frame_count_);

            {
                // 发布最新检测结果，使用互斥锁，因为Video 线程会并发读 latest_detection_
                std::lock_guard<std::mutex> lock(detection_mutex_);
                if(input_generation == input_generation_.load())
                {
                    latest_detection_.detections = detections;
                    latest_detection_.source_pts = frame.pts;
                    latest_detection_.frame_width = frame.width;
                    latest_detection_.frame_height = frame.height;
                    latest_detection_.valid = true;
                }
            }
        }

        // 先释放消费者持有的 buffer 引用，再减少正在消费的线程计数。
        managed_frame = ManagedVideoFrame();
        endFrameConsumer();

        if(!success)
        {
            inference_failed_ = true;
            break;
        }
    }

    if(inference_failed_)
    {
        printf("[%s] inference thread failed\n", name());
        stop_requested_ = true;
        frame_queue_->close();
        inference_queue_->close();
    }
}

/**
 * @brief 从 MPP 连续排出当前可用帧，并推入 Video/AI 队列。
 *
 * 第一次 getFrame 最多等待 timeout_ms，后续用 0 立即排空，避免一次调用无界
 * 阻塞。每个 MppFrame 的 buffer 分别 inc_ref 两次后 releaseFrame；Video/AI
 * ManagedVideoFrame 因而可异步消费，同时仍遵守 decoder reference frame 只读。
 *
 * @return 正常排空当前可用帧为 true；EOS、队列关闭或引用失败为 false。
 */
bool StreamPipeline::queueDecodedFrames(int timeout_ms)
{
    int wait_ms = timeout_ms;

    while(!stop_requested_)
    {
        VideoFrame frame = {};
        if(!decoder_.getFrame(frame, wait_ms))
            return true;

        // 首次等待之后，只取已经就绪的帧。
        wait_ms = 0;
        const bool eos = frame.eos;

        if(frame.buffer)
        {
            // 为同一底层 buffer 建立两份独立引用，分别交给视频和 AI 消费者。
            ManagedVideoFrame video_frame(frame);
            ManagedVideoFrame inference_frame(frame);
            decoder_.releaseFrame();

            if(!video_frame.valid() || !inference_frame.valid())
            {
                decode_failed_ = true;
                return false;
            }

            ++decoded_frame_count_;
            benchmark_.add("decoded");
            const BoundedQueueStats video_before = frame_queue_->stats();
            const BoundedQueueStats ai_before = inference_queue_->stats();
            //push 到双队列
            if(!frame_queue_->push(std::move(video_frame)))
                return false;
            if(!inference_queue_->push(std::move(inference_frame)))
                return false;
            const BoundedQueueStats video_after = frame_queue_->stats();
            const BoundedQueueStats ai_after = inference_queue_->stats();
            benchmark_.add("video_depth", video_after.current_depth);
            benchmark_.add("ai_depth", ai_after.current_depth);
            benchmark_.add("video_drop", video_after.dropped - video_before.dropped);
            benchmark_.add("ai_drop", ai_after.dropped - ai_before.dropped);
        }
        else
        {
            decoder_.releaseFrame();
        }

        if(eos)
            return false;
    }

    return false;
}

/**
 * @brief Video 消费路径：取得最新检测、生成 Overlay，并发布 Mosaic 或编码推流。
 *
 * 该函数不等待 AI 。latestDetectionsForFrame 取最近一次完整发布的检测结果，
 * Overlay 在独立 DMA buffer 上绘制，保持 decoder reference frame
 * 只读。Mosaic 模式到 publish 即完成；独立模式执行 Encoder→RtmpSink。网络
 * 暂断时丢弃当前输出而不积压历史帧，下一帧继续尝试，维持低延迟。
 *
 * @return 本帧完成或被可恢复网络断开安全跳过时为 true。
 */
bool StreamPipeline::processVideoFrame(const VideoFrame& frame)
{
    // 独立输出由本路编码，Mosaic 的编码器只接收合成画布。
    if(!mosaic_compositor_)
    {
        if(!output_initialized_ && !initializeOutput(frame))
            return false;

        if(!encoder_.matchesFrame(frame))
        {
            printf(
                "[%s] decoded frame format changed after output initialization; "
                "dynamic output reconfiguration is unsupported\n",
                name());
            return false;
        }
    }

    int64_t detection_pts = -1;
    const auto detections = latestDetectionsForFrame(frame, detection_pts);
    VideoFrame output_frame = {};
    const auto overlay_start = BenchmarkStats::Clock::now();
    if(!overlay_.draw(frame, detections, output_frame))
        return false;

    if(!mosaic_compositor_)
        return encodeAndWrite(output_frame, detection_pts);

    benchmark_.latency("overlay_ms", overlay_start);
    const auto publish_start = BenchmarkStats::Clock::now();
    if(!mosaic_compositor_->publish(mosaic_stream_index_, output_frame))
        return false;

    benchmark_.latency("publish_ms", publish_start);
    benchmark_.add("snapshot");
    recordVideoOutput(detection_pts);
    return true;
}

bool StreamPipeline::encodeAndWrite(const VideoFrame& frame, int64_t detection_pts)
{
    if(!ensureSinkConnected())
    {
        if(!isRetryableRtmpOutput(config_.output_url))
            return false;
        // 重连期间仍按原节奏消费帧，避免积压或快速耗尽文件输入。
        paceRealtimeOutput();
        return true;
    }

    // 保证送 Encoder 的 PTS 严格单调
    int64_t output_pts = frame.pts;
    if(output_pts <= last_output_pts_)
        output_pts = last_output_pts_ + 1;
    last_output_pts_ = output_pts;

    EncodedPacket encoded_packet;
    if(!encoder_.encode(frame, output_pts, encoded_packet))
        return false;

    paceRealtimeOutput();
    if(!sink_.write(encoded_packet))
    {
        markSinkDisconnected();
        return true;
    }

    recordVideoOutput(detection_pts);
    return true;
}

void StreamPipeline::recordVideoOutput(int64_t detection_pts)
{
    ++frame_count_;
    last_video_output_time_ = std::chrono::steady_clock::now();
    if(frame_count_ == 1)
        first_video_output_time_ = last_video_output_time_;

    if(frame_count_ % 30 == 0)
    {
        printf("[%s] %s=%d latest_detection_pts=%lld\n",
               name(), mosaic_compositor_ ? "mosaic_snapshot" : "video_output",
               frame_count_, static_cast<long long>(detection_pts));
    }
}

/**
 * @brief 根据首个实际视频帧一次性初始化独立 MPP Encoder 和 codec header。
 *
 * Camera FPS 来自 V4L2 配置，MP4/RTSP FPS 来自 FFmpeg stream；尺寸和 stride
 * 必须直接取 frame。sink 延迟到 ensureSinkConnected 打开，使 RTMP Server 暂时
 * 不在线时 Pipeline 仍可继续处理和重试。
 */
bool StreamPipeline::initializeOutput(const VideoFrame& frame)
{
    const int output_fps = config_.input_type == "camera"
        ? camera_source_.fps()
        : source_.fps();

    if(!encoder_.init(
        frame.width,
        frame.height,
        frame.hor_stride,
        frame.ver_stride,
        output_fps))
    {
        return false;
    }

    if(!encoder_.getHeader(codec_header_))
        return false;

    output_width_ = frame.width;
    output_height_ = frame.height;
    output_fps_ = output_fps;
    output_initialized_ = true;
    return true;
}

/**
 * @brief 检查 RTMP 是否连通，断线时尝试重连。
 *
 * RTMP 失败后按一秒退避，期间 Video 线程继续取新帧但不排队输出。连接成功后
 * 请求 IDR；配合 encoder 的 EACH_IDR SPS/PPS，新会话可从关键帧建立解码状态。
 * 文件输出不可重连，open 失败由调用者判定为致命错误。
 */
bool StreamPipeline::ensureSinkConnected()
{
    if(sink_.isOpen())
        return true;

    const bool retryable = isRetryableRtmpOutput(config_.output_url);
    const std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    if(retryable && now < next_sink_retry_time_)
        return false;

    const bool reconnect = sink_ever_connected_;
    if(reconnect)
    {
        ++rtmp_reconnect_attempt_count_;
        printf(
            "[%s] RTMP reconnect attempt=%zu\n",
            name(),
            rtmp_reconnect_attempt_count_);
    }
    else
    {
        printf("[%s] RTMP connection attempt\n", name());
    }

    if(!sink_.open(
        config_.output_url,
        output_width_,
        output_height_,
        output_fps_,
        codec_header_))
    {
        if(!retryable)
            return false;

        next_sink_retry_time_ = now +
            std::chrono::milliseconds(kReconnectDelayMs);
        return false;
    }

    sink_ever_connected_ = true;
    next_sink_retry_time_ = now;
    if(reconnect)
    {
        ++rtmp_reconnect_success_count_;
        printf("[%s] RTMP reconnected, requesting IDR\n", name());
    }
    else
    {
        printf("[%s] RTMP connected, requesting IDR\n", name());
    }

    if(!encoder_.requestIdr())
    {
        markSinkDisconnected();
        return false;
    }

    return true;
}

/** @brief 关闭发生写错误的 RTMP sink，并安排下一次连接尝试。 */
void StreamPipeline::markSinkDisconnected()
{
    if(!sink_.isOpen())
        return;

    printf("[%s] RTMP disconnected\n", name());
    sink_.close();
    next_sink_retry_time_ = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(kReconnectDelayMs);
}

/**
 * @brief 按输入名义 FPS 对实时 URL 输出做单调时钟节拍限制。
 *
 * 本地 MP4 demux 可远快于实时，如果不 pacing 会瞬间推完整段视频。sleep_until
 * 只在处理快于帧周期时等待；若处理已经落后则不额外睡眠，也不补发历史帧。
 */
void StreamPipeline::paceRealtimeOutput()
{
    const int source_fps = config_.input_type == "camera"
        ? camera_source_.fps()
        : source_.fps();
    if(!isRealtimeOutput(config_.output_url) || source_fps <= 0)
        return;

    std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    if(!output_pacing_started_)
    {
        output_pacing_started_ = true;
        last_paced_output_time_ = now;
        return;
    }

    const int64_t frame_interval_us = 1000000LL / source_fps;
    const std::chrono::steady_clock::time_point target_time =
        last_paced_output_time_ +
        std::chrono::microseconds(frame_interval_us);

    if(target_time > now)
    {
        std::this_thread::sleep_until(target_time);
        now = std::chrono::steady_clock::now();
    }

    last_paced_output_time_ = now;
}

/**
 * @brief 复制一份可用于当前视频帧的 latest Detection snapshot。
 *
 * @param frame 当前 Video 消费帧。
 * @param detection_pts 返回快照来源 PTS，供状态日志观察延迟。
 * @return 尺寸一致且快照不来自未来时的检测列表，否则返回空列表。
 *
 * 返回 vector 副本后立即释放 mutex，Overlay 绘制不会长时间阻塞 AI 发布。
 */
std::vector<Detection> StreamPipeline::latestDetectionsForFrame(
    const VideoFrame& frame,
    int64_t& detection_pts) const
{
    std::lock_guard<std::mutex> lock(detection_mutex_);
    detection_pts = latest_detection_.source_pts;

    if(!latest_detection_.valid ||
       latest_detection_.frame_width != frame.width ||
       latest_detection_.frame_height != frame.height ||
       latest_detection_.source_pts > frame.pts)
    {
        return std::vector<Detection>();
    }

    const int fps = config_.input_type == "camera" ? 1000 : source_.fps();
    if(fps > 0)
        benchmark_.add("detection_age_ms",
            static_cast<double>(frame.pts - latest_detection_.source_pts) * 1000.0 / fps);
    return latest_detection_.detections;
}

/**
 * @brief 根据首末完成时刻计算事件平均频率。
 * @param frame_count 完成事件数。
 * @param first_time/last_time steady_clock 时间点。
 * @return 至少两个事件且时间为正时返回 (N-1)/秒，否则 0。
 */
double StreamPipeline::calculateFps(
    int frame_count,
    const std::chrono::steady_clock::time_point& first_time,
    const std::chrono::steady_clock::time_point& last_time)
{
    if(frame_count < 2)
        return 0.0;

    const double seconds =
        std::chrono::duration_cast<std::chrono::microseconds>(
            last_time - first_time)
            .count() / 1000000.0;
    return seconds > 0.0 ? (frame_count - 1) / seconds : 0.0;
}

/**
 * @brief 低频打印检测数量和前五个框，用于板端功能回归。
 *
 * 仅首帧和每 30 次推理输出，避免逐帧终端 I/O 降低 AI FPS。
 */
void StreamPipeline::printDetections(
    const std::vector<Detection>& detections,
    int64_t source_pts,
    int inference_index) const
{
    if(inference_index != 1 && inference_index % 30 != 0)
        return;

    printf(
        "[%s] inference=%d source_pts=%lld detections=%zu",
        name(),
        inference_index,
        static_cast<long long>(source_pts),
        detections.size());

    size_t print_count = detections.size() < 5 ? detections.size() : 5;
    for(size_t index = 0; index < print_count; ++index)
    {
        const Detection& detection = detections[index];
        printf(
            " | %s %.2f [%.0f,%.0f,%.0f,%.0f]",
            detection.label.c_str(),
            detection.confidence,
            detection.x1,
            detection.y1,
            detection.x2,
            detection.y2);
    }

    printf("\n");
}

/** @brief 单路 CLI 提供默认名称，多路名称由 Manager 校验。 */
const char* StreamPipeline::name() const
{
    return config_.name.c_str();
}
