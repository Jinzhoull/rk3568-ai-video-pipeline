#include "stream_pipeline.h"

#include <string.h>
#include <stdio.h>
#include <thread>

namespace
{
const int kRealtimeOutputFps = 2;

bool isRealtimeOutput(const std::string& output_url)
{
    return output_url.compare(0, 7, "rtmp://") == 0 ||
           output_url.compare(0, 7, "rtsp://") == 0;
}
}

StreamPipeline::StreamPipeline()
    : frame_count_(0),
      decoded_frame_count_(0),
      last_output_pts_(-1),
      output_initialized_(false),
      stop_requested_(false),
      decode_failed_(false)
{
    memset(&queue_stats_, 0, sizeof(queue_stats_));
}

bool StreamPipeline::run(const PipelineConfig& config)
{
    config_ = config;
    frame_count_ = 0;
    decoded_frame_count_ = 0;
    last_output_pts_ = -1;
    output_initialized_ = false;
    stop_requested_ = false;
    decode_failed_ = false;
    memset(&queue_stats_, 0, sizeof(queue_stats_));

    if(config_.queue_capacity <= 0)
        config_.queue_capacity = 3;

    frame_queue_.reset(
        new BoundedQueue<ManagedVideoFrame>(config_.queue_capacity));

    printf(
        "[%s] pipeline initializing, frame_queue_capacity=%d, "
        "drop_policy=drop-oldest\n",
        name(),
        config_.queue_capacity);

    if(!source_.open(config_.input_url))
        return false;

    if(!decoder_.init())
        return false;

    if(!detector_.loadModel(config_.model_path, config_.labels_path))
        return false;

    if(!rga_processor_.init(
        detector_.inputWidth(), detector_.inputHeight()))
    {
        return false;
    }

    bool failed = false;
    std::thread decode_thread(&StreamPipeline::decodeLoop, this);

    ManagedVideoFrame managed_frame;
    while(frame_queue_->waitPop(managed_frame))
    {
        if(!processFrame(managed_frame.frame()))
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
    decode_thread.join();
    queue_stats_ = frame_queue_->stats();

    sink_.close();

    if(failed || decode_failed_ || frame_count_ == 0)
    {
        printf(
            "[%s] pipeline failed: decoded=%d processed=%d dropped=%zu "
            "max_queue_depth=%zu rga_direct=%zu rga_copied=%zu "
            "overlay_frames=%zu overlay_detections=%zu\n",
            name(),
            decoded_frame_count_,
            frame_count_,
            queue_stats_.dropped,
            queue_stats_.maximum_depth,
            rga_processor_.directFrameCount(),
            rga_processor_.sourceCopyCount(),
            overlay_.renderedFrameCount(),
            overlay_.renderedDetectionCount());
        return false;
    }

    printf(
        "[%s] pipeline completed: decoded=%d processed=%d dropped=%zu "
        "max_queue_depth=%zu rga_direct=%zu rga_copied=%zu "
        "overlay_frames=%zu overlay_detections=%zu\n",
        name(),
        decoded_frame_count_,
        frame_count_,
        queue_stats_.dropped,
        queue_stats_.maximum_depth,
        rga_processor_.directFrameCount(),
        rga_processor_.sourceCopyCount(),
        overlay_.renderedFrameCount(),
        overlay_.renderedDetectionCount());
    return true;
}

int StreamPipeline::frameCount() const
{
    return frame_count_;
}

int StreamPipeline::decodedFrameCount() const
{
    return decoded_frame_count_;
}

size_t StreamPipeline::droppedFrameCount() const
{
    return queue_stats_.dropped;
}

size_t StreamPipeline::maximumQueueDepth() const
{
    return queue_stats_.maximum_depth;
}

size_t StreamPipeline::directRgaFrameCount() const
{
    return rga_processor_.directFrameCount();
}

size_t StreamPipeline::copiedRgaFrameCount() const
{
    return rga_processor_.sourceCopyCount();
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
            ManagedVideoFrame managed_frame(frame);
            decoder_.releaseFrame();

            if(!managed_frame.valid())
            {
                decode_failed_ = true;
                return false;
            }

            ++decoded_frame_count_;
            if(!frame_queue_->push(std::move(managed_frame)))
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

bool StreamPipeline::processFrame(const VideoFrame& frame)
{
    if(!output_initialized_ && !initializeOutput(frame))
        return false;

    uint8_t* rgb_data = nullptr;
    size_t rgb_size = 0;
    if(!rga_processor_.process(frame, rgb_data, rgb_size))
        return false;

    std::vector<Detection> detections;
    if(!detector_.inference(
        rgb_data,
        rgb_size,
        frame.width,
        frame.height,
        detections))
    {
        return false;
    }

    if(!detections.empty() || frame_count_ % 30 == 0)
        printDetections(detections, frame.pts);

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

    if(!sink_.write(encoded_packet))
        return false;

    ++frame_count_;
    if(frame_count_ % 30 == 0)
        printf("[%s] processed %d frames\n", name(), frame_count_);

    return true;
}

bool StreamPipeline::initializeOutput(const VideoFrame& frame)
{
    const int output_fps = isRealtimeOutput(config_.output_url)
                               ? kRealtimeOutputFps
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

void StreamPipeline::printDetections(
    const std::vector<Detection>& detections,
    int64_t source_pts) const
{
    printf(
        "[%s] frame=%d source_pts=%lld detections=%zu",
        name(),
        frame_count_,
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
