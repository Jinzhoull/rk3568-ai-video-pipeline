#include "stream_pipeline.h"

#include <stdio.h>
#include <string.h>
#include <thread>

#include "mosaic_compositor.h"

namespace
{
const size_t kInferenceQueueCapacity = 1;
const int kReconnectDelayMs = 1000;

bool isRealtimeOutput(const std::string& output_url)
{
    return output_url.compare(0, 7, "rtmp://") == 0 ||
           output_url.compare(0, 7, "rtsp://") == 0;
}

bool isRetryableRtmpOutput(const std::string& output_url)
{
    return output_url.compare(0, 7, "rtmp://") == 0;
}

bool isRtspInput(const std::string& input_url)
{
    return input_url.compare(0, 7, "rtsp://") == 0;
}
}

StreamPipeline::StreamPipeline()
    : mosaic_compositor_(nullptr),
      mosaic_stream_index_(0),
      frame_count_(0),
      decoded_frame_count_(0),
      inference_frame_count_(0),
      inference_detection_count_(0),
      last_output_pts_(-1),
      output_initialized_(false),
      output_pacing_started_(false),
      output_width_(0),
      output_height_(0),
      output_hor_stride_(0),
      output_ver_stride_(0),
      output_fps_(0),
      sink_ever_connected_(false),
      rtsp_reconnect_attempt_count_(0),
      rtsp_reconnect_success_count_(0),
      rtmp_reconnect_attempt_count_(0),
      rtmp_reconnect_success_count_(0),
      stop_requested_(false),
      decode_failed_(false),
      inference_failed_(false),
      input_generation_(0),
      input_reconnecting_(false),
      active_frame_consumers_(0),
      video_timing_started_(false),
      inference_timing_started_(false)
{
    memset(&queue_stats_, 0, sizeof(queue_stats_));
    memset(&inference_queue_stats_, 0, sizeof(inference_queue_stats_));
    latest_detection_.source_pts = -1;
    latest_detection_.frame_width = 0;
    latest_detection_.frame_height = 0;
    latest_detection_.valid = false;
}

bool StreamPipeline::run(
    const PipelineConfig& config,
    MosaicCompositor* mosaic_compositor,
    size_t mosaic_stream_index)
{
    config_ = config;
    mosaic_compositor_ = mosaic_compositor;
    mosaic_stream_index_ = mosaic_stream_index;
    frame_count_ = 0;
    decoded_frame_count_ = 0;
    inference_frame_count_ = 0;
    inference_detection_count_ = 0;
    ai_pipeline_stats_.reset();
    last_output_pts_ = -1;
    output_initialized_ = false;
    output_pacing_started_ = false;
    output_width_ = 0;
    output_height_ = 0;
    output_hor_stride_ = 0;
    output_ver_stride_ = 0;
    output_fps_ = 0;
    codec_header_.clear();
    sink_ever_connected_ = false;
    next_sink_retry_time_ = std::chrono::steady_clock::now();
    rtsp_reconnect_attempt_count_ = 0;
    rtsp_reconnect_success_count_ = 0;
    rtmp_reconnect_attempt_count_ = 0;
    rtmp_reconnect_success_count_ = 0;
    stop_requested_ = false;
    decode_failed_ = false;
    inference_failed_ = false;
    input_generation_ = 0;
    input_reconnecting_ = false;
    active_frame_consumers_ = 0;
    video_timing_started_ = false;
    inference_timing_started_ = false;
    memset(&queue_stats_, 0, sizeof(queue_stats_));
    memset(&inference_queue_stats_, 0, sizeof(inference_queue_stats_));

    {
        std::lock_guard<std::mutex> lock(detection_mutex_);
        latest_detection_.detections.clear();
        latest_detection_.source_pts = -1;
        latest_detection_.frame_width = 0;
        latest_detection_.frame_height = 0;
        latest_detection_.valid = false;
    }

    if(config_.queue_capacity <= 0)
        config_.queue_capacity = 3;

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

    if(!detector_.loadModel(config_.model_path, config_.labels_path))
        return false;

    if(!rga_processor_.init(
        detector_.inputWidth(), detector_.inputHeight()))
    {
        return false;
    }

    bool failed = false;
    std::thread decode_thread(&StreamPipeline::decodeLoop, this);
    std::thread inference_thread(&StreamPipeline::inferenceLoop, this);

    ManagedVideoFrame managed_frame;
    while(frame_queue_->waitPop(managed_frame))
    {
        if(!beginFrameConsumer())
        {
            managed_frame = ManagedVideoFrame();
            continue;
        }

        bool frame_failed = false;
        if(inference_failed_)
        {
            frame_failed = true;
        }
        else if(!processVideoFrame(managed_frame.frame()))
        {
            frame_failed = true;
        }

        const bool reached_max_frames = config_.max_frames > 0 &&
            frame_count_ >= config_.max_frames;
        managed_frame = ManagedVideoFrame();
        endFrameConsumer();

        if(frame_failed)
        {
            failed = true;
            break;
        }

        if(reached_max_frames)
        {
            stop_requested_ = true;
            break;
        }
    }

    if(failed)
        stop_requested_ = true;

    frame_queue_->close();
    inference_queue_->close();
    decode_thread.join();
    inference_thread.join();
    queue_stats_ = frame_queue_->stats();
    inference_queue_stats_ = inference_queue_->stats();

    sink_.close();

    if(mosaic_compositor_)
        mosaic_compositor_->invalidate(mosaic_stream_index_);

    rga_processor_.printProfilingStats();
    detector_.printProfilingStats();
    printLatencyStats("AI Pipeline total", ai_pipeline_stats_);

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

int StreamPipeline::frameCount() const
{
    return frame_count_;
}

int StreamPipeline::decodedFrameCount() const
{
    return decoded_frame_count_;
}

int StreamPipeline::inferenceFrameCount() const
{
    return inference_frame_count_;
}

size_t StreamPipeline::droppedFrameCount() const
{
    return queue_stats_.dropped;
}

size_t StreamPipeline::maximumQueueDepth() const
{
    return queue_stats_.maximum_depth;
}

size_t StreamPipeline::inferenceDroppedFrameCount() const
{
    return inference_queue_stats_.dropped;
}

size_t StreamPipeline::inferenceMaximumQueueDepth() const
{
    return inference_queue_stats_.maximum_depth;
}

size_t StreamPipeline::directRgaFrameCount() const
{
    return rga_processor_.directFrameCount();
}

size_t StreamPipeline::copiedRgaFrameCount() const
{
    return rga_processor_.sourceCopyCount();
}

double StreamPipeline::videoOutputFps() const
{
    return calculateFps(
        frame_count_,
        video_timing_started_,
        first_video_output_time_,
        last_video_output_time_);
}

double StreamPipeline::inferenceFps() const
{
    return calculateFps(
        inference_frame_count_,
        inference_timing_started_,
        first_inference_time_,
        last_inference_time_);
}

void StreamPipeline::decodeLoop()
{
    if(config_.input_type == "camera")
    {
        while(!stop_requested_)
        {
            if(!queueCameraFrame(500))
            {
                if(!stop_requested_) decode_failed_ = true;
                break;
            }
        }
        frame_queue_->close(); inference_queue_->close(); return;
    }
    std::vector<uint8_t> packet_data;
    int64_t packet_pts = 0;
    int64_t packet_dts = 0;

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

        bool packet_accepted = false;
        while(!stop_requested_ && !packet_accepted)
        {
            DecoderSendStatus send_status = decoder_.sendPacket(
                packet_data.data(),
                packet_data.size(),
                packet_pts,
                packet_dts);

            if(send_status == DecoderSendStatus::Accepted)
            {
                packet_accepted = true;
            }
            else if(send_status == DecoderSendStatus::Retry)
            {
                if(!queueDecodedFrames(10))
                {
                    if(!stop_requested_)
                        decode_failed_ = true;
                    break;
                }
            }
            else
            {
                decode_failed_ = true;
                break;
            }
        }

        if(stop_requested_ || decode_failed_ || !packet_accepted)
            break;

        if(!queueDecodedFrames(2))
        {
            if(!stop_requested_)
                decode_failed_ = true;
            break;
        }
    }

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

bool StreamPipeline::queueCameraFrame(int timeout_ms)
{
    VideoFrame frame = {};
    if(!camera_source_.readFrame(frame, timeout_ms))
        return !stop_requested_;
    ManagedVideoFrame video_frame(frame);
    ManagedVideoFrame inference_frame(frame);
    mpp_buffer_put(frame.buffer);
    if(!video_frame.valid() || !inference_frame.valid()) return false;
    ++decoded_frame_count_;
    return frame_queue_->push(std::move(video_frame)) &&
           inference_queue_->push(std::move(inference_frame));
}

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
    latest_detection_.detections.clear();
    latest_detection_.source_pts = -1;
    latest_detection_.frame_width = 0;
    latest_detection_.frame_height = 0;
    latest_detection_.valid = false;

    if(mosaic_compositor_)
        mosaic_compositor_->invalidate(mosaic_stream_index_);
}

void StreamPipeline::endInputReconnect()
{
    std::lock_guard<std::mutex> lock(reconnect_mutex_);
    input_reconnecting_ = false;
    reconnect_condition_.notify_all();
}

bool StreamPipeline::beginFrameConsumer()
{
    std::lock_guard<std::mutex> lock(reconnect_mutex_);
    if(input_reconnecting_)
        return false;

    ++active_frame_consumers_;
    return true;
}

void StreamPipeline::endFrameConsumer()
{
    std::lock_guard<std::mutex> lock(reconnect_mutex_);
    if(active_frame_consumers_ > 0)
        --active_frame_consumers_;
    reconnect_condition_.notify_all();
}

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

        bool frame_failed = false;
        const VideoFrame& frame = managed_frame.frame();
        const uint64_t input_generation = input_generation_.load();
        const std::chrono::steady_clock::time_point pipeline_start =
            std::chrono::steady_clock::now();
        uint8_t* rgb_data = nullptr;
        size_t rgb_size = 0;
        if(!rga_processor_.process(frame, rgb_data, rgb_size))
        {
            frame_failed = true;
        }

        std::vector<Detection> detections;
        if(!frame_failed && !detector_.inference(
            rgb_data,
            rgb_size,
            frame.width,
            frame.height,
            detections))
        {
            frame_failed = true;
        }

        if(!frame_failed)
        {
            ai_pipeline_stats_.add(
                std::chrono::steady_clock::now() - pipeline_start);

            ++inference_frame_count_;
            inference_detection_count_ += detections.size();
            const std::chrono::steady_clock::time_point now =
                std::chrono::steady_clock::now();
            if(!inference_timing_started_)
            {
                first_inference_time_ = now;
                inference_timing_started_ = true;
            }
            last_inference_time_ = now;

            printDetections(detections, frame.pts, inference_frame_count_);

            {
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

        managed_frame = ManagedVideoFrame();
        endFrameConsumer();

        if(frame_failed)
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

bool StreamPipeline::queueDecodedFrames(int timeout_ms)
{
    bool first_poll = true;

    while(!stop_requested_)
    {
        VideoFrame frame = {};
        if(!decoder_.getFrame(frame, first_poll ? timeout_ms : 0))
            return true;

        first_poll = false;
        bool eos = frame.eos;

        if(frame.buffer)
        {
            ManagedVideoFrame video_frame(frame);
            ManagedVideoFrame inference_frame(frame);
            decoder_.releaseFrame();

            if(!video_frame.valid() || !inference_frame.valid())
            {
                decode_failed_ = true;
                return false;
            }

            ++decoded_frame_count_;
            if(!frame_queue_->push(std::move(video_frame)))
                return false;
            if(!inference_queue_->push(std::move(inference_frame)))
                return false;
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

bool StreamPipeline::processVideoFrame(const VideoFrame& frame)
{
    if(mosaic_compositor_)
    {
        int64_t detection_pts = -1;
        const std::vector<Detection> detections =
            latestDetectionsForFrame(frame, detection_pts);
        VideoFrame overlay_frame = {};
        if(!overlay_.draw(frame, detections, overlay_frame))
            return false;
        if(!mosaic_compositor_->publish(mosaic_stream_index_, overlay_frame))
            return false;

        ++frame_count_;
        const std::chrono::steady_clock::time_point now =
            std::chrono::steady_clock::now();
        if(!video_timing_started_)
        {
            first_video_output_time_ = now;
            video_timing_started_ = true;
        }
        last_video_output_time_ = now;

        if(frame_count_ % 30 == 0)
        {
            printf(
                "[%s] mosaic_snapshot=%d latest_detection_pts=%lld\n",
                name(),
                frame_count_,
                static_cast<long long>(detection_pts));
        }
        return true;
    }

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

    int64_t detection_pts = -1;
    const std::vector<Detection> detections =
        latestDetectionsForFrame(frame, detection_pts);

    VideoFrame output_frame = {};
    if(!overlay_.draw(frame, detections, output_frame))
        return false;

    if(!ensureSinkConnected())
    {
        if(!isRetryableRtmpOutput(config_.output_url))
            return false;
        paceRealtimeOutput();
        return true;
    }

    int64_t output_pts = frame.pts;
    if(output_pts <= last_output_pts_)
        output_pts = last_output_pts_ + 1;
    last_output_pts_ = output_pts;

    EncodedPacket encoded_packet;
    if(!encoder_.encode(output_frame, output_pts, encoded_packet))
        return false;

    paceRealtimeOutput();

    if(!sink_.write(encoded_packet))
    {
        markSinkDisconnected();
        return true;
    }

    ++frame_count_;
    const std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    if(!video_timing_started_)
    {
        first_video_output_time_ = now;
        video_timing_started_ = true;
    }
    last_video_output_time_ = now;

    if(frame_count_ % 30 == 0)
    {
        printf(
            "[%s] video_output=%d latest_detection_pts=%lld\n",
            name(),
            frame_count_,
            static_cast<long long>(detection_pts));
    }

    return true;
}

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
    output_hor_stride_ = frame.hor_stride;
    output_ver_stride_ = frame.ver_stride;
    output_fps_ = output_fps;
    output_initialized_ = true;
    return true;
}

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

void StreamPipeline::markSinkDisconnected()
{
    if(!sink_.isOpen())
        return;

    printf("[%s] RTMP disconnected\n", name());
    sink_.close();
    next_sink_retry_time_ = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(kReconnectDelayMs);
}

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

    return latest_detection_.detections;
}

double StreamPipeline::calculateFps(
    int frame_count,
    bool timing_started,
    const std::chrono::steady_clock::time_point& first_time,
    const std::chrono::steady_clock::time_point& last_time)
{
    if(!timing_started || frame_count < 2)
        return 0.0;

    const double seconds =
        std::chrono::duration_cast<std::chrono::microseconds>(
            last_time - first_time)
            .count() / 1000000.0;
    return seconds > 0.0 ? (frame_count - 1) / seconds : 0.0;
}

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

const char* StreamPipeline::name() const
{
    return config_.name.empty() ? "stream" : config_.name.c_str();
}
