/*
 * 每路视频有两个队列。视频线程负责画框和输出，AI 线程独立更新检测结果。
 */
#include "stream_pipeline.h"

#include <stdio.h>
#include <thread>
#include <cmath>

#include "mosaic_compositor.h"

namespace
{
const size_t kInferenceQueueCapacity = 1;// AI 队列容量固定为 1，保证最新帧覆盖旧帧。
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
 * @brief 启动一路视频处理。
 * 取帧和推理各用一个线程，当前线程负责视频输出。
 * 多路输出模式下，按配置顺序把画面交给合成线程。
 */
bool StreamPipeline::run(
    const PipelineConfig& config,
    MosaicCompositor* mosaic_compositor,
    size_t mosaic_stream_index)
{
    // 每路单独创建处理实例，计数和线程状态互不影响。
    config_ = config;
    benchmark_.start(config.name);
    mosaic_compositor_ = mosaic_compositor;
    mosaic_stream_index_ = mosaic_stream_index;
    next_sink_retry_time_ = std::chrono::steady_clock::now();

    // 视频队列容量由配置指定；AI 队列容量固定为 1，保证最新帧覆盖旧帧。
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

    // 取出视频帧，画框后直接编码或交给合成线程。
    ManagedVideoFrame managed_frame;
    while(frame_queue_->waitPop(managed_frame))
    {
        if(!beginFrameConsumer())  // 重连时丢弃已出队的旧帧。
        {
            managed_frame = ManagedVideoFrame();
            continue;
        }

        // 推理失败时跳过视频处理，仍需释放当前帧并通知重连线程。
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

/** @brief 统计已写出的帧数。多路输出模式下，统计交给合成线程的帧数。 */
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
 * @brief 把摄像头或解码器输出的 NV12 帧送入两个队列。
 * 文件读完后取出解码器中剩余的帧。RTSP 中断时尝试重连。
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

/** @brief 摄像头交出一份缓冲区引用。两个队列各自持有引用后，就能归还这一份。 */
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
 * @brief 每秒重试一次 RTSP 连接。
 * 新码流不能沿用旧参考帧，连接恢复后需要重建解码器。
 * 若分辨率变了，已有编码器无法继续使用。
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
 * @brief 重连前清空两个队列，等视频和 AI 线程用完手里的帧。
 * 随后清除旧检测结果和对应画面，防止断线前的内容出现在新视频里。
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

/** @brief 重连期间跳过旧帧，否则登记一个正在用帧的线程。 */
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
 * @brief AI 线程每次只取最新一帧。
 * 若推理期间发生重连，丢弃这次结果，避免把旧画面的框画到新画面上。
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
        // 记下当前连接编号，推理结束后检查输入是否已重连。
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
                // 加锁更新检测框和时间戳，避免视频线程读到不完整的结果。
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
 * @brief 第一次取帧可以等待，后续只取已经解码好的帧。
 * 归还解码器的帧之前，先给两个队列各保留一份缓冲区引用。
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
 * @brief 视频线程直接使用最近一次检测结果，无需等待推理。
 * 独立输出时直接编码推流。多路输出模式下，把画好的帧交给合成线程。
 */
bool StreamPipeline::processVideoFrame(const VideoFrame& frame)
{
    // 独立输出模式的初始化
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

    // 取最近一次检测结果
    int64_t detection_pts = -1;
    const auto detections = latestDetectionsForFrame(frame, detection_pts);
    // 画框
    VideoFrame output_frame = {};
    const auto overlay_start = BenchmarkStats::Clock::now();
    if(!overlay_.draw(frame, detections, output_frame))
        return false;

    // 独立输出路径 直接编码发送
    if(!mosaic_compositor_)
        return encodeAndWrite(output_frame, detection_pts);

    benchmark_.latency("overlay_ms", overlay_start);
    const auto publish_start = BenchmarkStats::Clock::now();
    //多路模式  output_frame交给合成器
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

/** @brief 按首帧的有效尺寸和实际行跨度初始化编码器。连接推流服务器时再发送编码参数。 */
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
 * @brief 推流失败后每秒重试一次，等待期间跳过当前帧。
 * 恢复连接后请求关键帧，让播放器拿到 SPS/PPS 后能立即开始解码。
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

/** @brief 按输入帧率控制发送节奏，避免本地文件被一次推完。已经落后时不再等待。 */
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
 * @brief 只使用与当前画面尺寸一致、时间戳不晚于当前帧的检测结果。
 * 同时返回检测所用原图的时间戳，便于查看结果有多旧。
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
