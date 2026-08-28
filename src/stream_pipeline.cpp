#include "stream_pipeline.h"

#include "shared_npu_scheduler.h"

#include <stdio.h>
#include <string.h>
#include <thread>

namespace
{
const size_t kInferenceQueueCapacity = 1;

bool isRealtimeOutput(const std::string& output_url)
{
    return output_url.compare(0, 7, "rtmp://") == 0 ||
           output_url.compare(0, 7, "rtsp://") == 0;
}
}

StreamPipeline::StreamPipeline()
    : npu_scheduler_(nullptr),
      frame_count_(0),
      decoded_frame_count_(0),
      inference_frame_count_(0),
      inference_detection_count_(0),
      last_output_pts_(-1),
      output_initialized_(false),
      output_pacing_started_(false),
      stop_requested_(false),
      decode_failed_(false),
      inference_failed_(false),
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
    SharedNpuScheduler* npu_scheduler)
{
    config_ = config;
    npu_scheduler_ = npu_scheduler;
    frame_count_ = 0;
    decoded_frame_count_ = 0;
    inference_frame_count_ = 0;
    inference_detection_count_ = 0;
    ai_pipeline_stats_.reset();
    last_output_pts_ = -1;
    output_initialized_ = false;
    output_pacing_started_ = false;
    stop_requested_ = false;
    decode_failed_ = false;
    inference_failed_ = false;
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

    if(!source_.open(config_.input_url))
        return false;

    if(!decoder_.init())
        return false;

    if(npu_scheduler_)
    {
        if(!npu_scheduler_->ready())
            return false;
    }
    else if(!detector_.loadModel(config_.model_path, config_.labels_path))
    {
        return false;
    }

    if(!rga_processor_.init(
        npu_scheduler_ ? npu_scheduler_->inputWidth() : detector_.inputWidth(),
        npu_scheduler_ ? npu_scheduler_->inputHeight() : detector_.inputHeight()))
    {
        return false;
    }

    bool failed = false;
    std::thread decode_thread(&StreamPipeline::decodeLoop, this);
    std::thread inference_thread(&StreamPipeline::inferenceLoop, this);

    ManagedVideoFrame managed_frame;
    while(frame_queue_->waitPop(managed_frame))
    {
        if(inference_failed_)
        {
            failed = true;
            break;
        }

        if(!processVideoFrame(managed_frame.frame()))
        {
            failed = true;
            break;
        }

        if(config_.max_frames > 0 && frame_count_ >= config_.max_frames)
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

    rga_processor_.printProfilingStats();
    if(!npu_scheduler_)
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
        "ai_detections=%zu\n",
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
        inference_detection_count_);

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
    std::vector<uint8_t> packet_data;
    int64_t packet_pts = 0;
    int64_t packet_dts = 0;

    while(!stop_requested_ &&
          source_.readPacket(packet_data, packet_pts, packet_dts))
    {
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
                    break;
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
            break;
    }

    if(!stop_requested_ && !source_.eof())
        decode_failed_ = true;

    if(!stop_requested_ && !decode_failed_)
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

void StreamPipeline::inferenceLoop()
{
    ManagedVideoFrame managed_frame;
    while(inference_queue_->waitPop(managed_frame))
    {
        if(stop_requested_)
            break;

        const VideoFrame& frame = managed_frame.frame();
        const std::chrono::steady_clock::time_point pipeline_start =
            std::chrono::steady_clock::now();
        uint8_t* rgb_data = nullptr;
        size_t rgb_size = 0;
        if(!rga_processor_.process(frame, rgb_data, rgb_size))
        {
            inference_failed_ = true;
            break;
        }

        std::vector<Detection> detections;
        const bool inference_success = npu_scheduler_
            ? npu_scheduler_->infer(
                name(),
                rgb_data,
                rgb_size,
                frame.width,
                frame.height,
                detections)
            : detector_.inference(
                rgb_data,
                rgb_size,
                frame.width,
                frame.height,
                detections);
        if(!inference_success)
        {
            inference_failed_ = true;
            break;
        }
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
            latest_detection_.detections = detections;
            latest_detection_.source_pts = frame.pts;
            latest_detection_.frame_width = frame.width;
            latest_detection_.frame_height = frame.height;
            latest_detection_.valid = true;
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
    if(!output_initialized_ && !initializeOutput(frame))
        return false;

    int64_t detection_pts = -1;
    const std::vector<Detection> detections =
        latestDetectionsForFrame(frame, detection_pts);

    VideoFrame output_frame = {};
    if(!overlay_.draw(frame, detections, output_frame))
        return false;

    int64_t output_pts = frame.pts;
    if(output_pts <= last_output_pts_)
        output_pts = last_output_pts_ + 1;
    last_output_pts_ = output_pts;

    EncodedPacket encoded_packet;
    if(!encoder_.encode(output_frame, output_pts, encoded_packet))
        return false;

    paceRealtimeOutput();

    if(!sink_.write(encoded_packet))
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
            "[%s] video_output=%d latest_detection_pts=%lld\n",
            name(),
            frame_count_,
            static_cast<long long>(detection_pts));
    }

    return true;
}

bool StreamPipeline::initializeOutput(const VideoFrame& frame)
{
    const int output_fps = source_.fps();

    if(!encoder_.init(
        frame.width,
        frame.height,
        frame.hor_stride,
        frame.ver_stride,
        output_fps))
    {
        return false;
    }

    std::vector<uint8_t> codec_header;
    if(!encoder_.getHeader(codec_header))
        return false;

    if(!sink_.open(
        config_.output_url,
        frame.width,
        frame.height,
        output_fps,
        codec_header))
    {
        return false;
    }

    output_initialized_ = true;
    return true;
}

void StreamPipeline::paceRealtimeOutput()
{
    if(!isRealtimeOutput(config_.output_url) || source_.fps() <= 0)
        return;

    std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    if(!output_pacing_started_)
    {
        output_pacing_started_ = true;
        last_paced_output_time_ = now;
        return;
    }

    const int64_t frame_interval_us = 1000000LL / source_.fps();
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
