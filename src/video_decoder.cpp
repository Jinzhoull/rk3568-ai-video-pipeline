#include "video_decoder.h"

#include <stdio.h>
#include <unistd.h>

#include "mpp_err.h"
#include "rk_mpi_cmd.h"

VideoDecoder::VideoDecoder()
    : ctx_(nullptr),
      mpi_(nullptr),
      group_(nullptr),
      current_frame_(nullptr)
{
}

VideoDecoder::~VideoDecoder()
{
    deinit();
}

void VideoDecoder::deinit()
{
    releaseFrame();

    if(ctx_)
    {
        if(mpi_)
            mpi_->reset(ctx_);
        mpp_destroy(ctx_);
    }

    ctx_ = nullptr;
    mpi_ = nullptr;

    if(group_)
        mpp_buffer_group_put(group_);

    group_ = nullptr;
}

bool VideoDecoder::init()
{
    deinit();

    MPP_RET ret = mpp_create(&ctx_, &mpi_);
    if(ret != MPP_OK)
    {
        printf("MPP decoder create failed: %d\n", ret);
        return false;
    }

    RK_U32 need_split = 1;
    ret = mpi_->control(ctx_, MPP_DEC_SET_PARSER_SPLIT_MODE, &need_split);
    if(ret != MPP_OK)
    {
        printf("MPP decoder parser config failed: %d\n", ret);
        return false;
    }

    ret = mpp_init(ctx_, MPP_CTX_DEC, MPP_VIDEO_CodingAVC);
    if(ret != MPP_OK)
    {
        printf("MPP decoder init failed: %d\n", ret);
        return false;
    }

    MppBufferType dma32_type = static_cast<MppBufferType>(
        MPP_BUFFER_TYPE_DMA_HEAP | MPP_BUFFER_FLAGS_DMA32);
    ret = mpp_buffer_group_get_internal(&group_, dma32_type);
    if(ret != MPP_OK)
    {
        printf(
            "MPP decoder DMA32 group unavailable, falling back to ION: %d\n",
            ret);
        ret = mpp_buffer_group_get_internal(&group_, MPP_BUFFER_TYPE_ION);
        if(ret != MPP_OK)
        {
            printf("MPP decoder buffer group failed: %d\n", ret);
            return false;
        }
    }

    printf("MPP decoder initialized with DMA32-preferred buffers\n");

    return true;
}

bool VideoDecoder::reset()
{
    printf("MPP decoder resetting for RTSP reconnect\n");
    deinit();
    return init();
}

DecoderSendStatus VideoDecoder::sendPacket(
    const uint8_t* data,
    int size,
    int64_t pts,
    int64_t dts)
{
    MppPacket packet = nullptr;

    if(mpp_packet_init(&packet, const_cast<uint8_t*>(data), size) != MPP_OK)
        return DecoderSendStatus::Failed;

    mpp_packet_set_pts(packet, pts);
    mpp_packet_set_dts(packet, dts);

    MPP_RET ret = mpi_->decode_put_packet(ctx_, packet);

    mpp_packet_deinit(&packet);

    if(ret == MPP_ERR_BUFFER_FULL)
        return DecoderSendStatus::Retry;

    if(ret != MPP_OK)
    {
        printf("MPP decoder send packet failed: %d\n", ret);
        return DecoderSendStatus::Failed;
    }

    return DecoderSendStatus::Accepted;
}

bool VideoDecoder::sendEos()
{
    MppPacket packet = nullptr;
    if(mpp_packet_init(&packet, nullptr, 0) != MPP_OK)
        return false;

    mpp_packet_set_eos(packet);
    MPP_RET ret = mpi_->decode_put_packet(ctx_, packet);
    mpp_packet_deinit(&packet);

    return ret == MPP_OK;
}

bool VideoDecoder::getFrame(VideoFrame& frame, int timeout_ms)
{
    releaseFrame();

    int waited_ms = 0;

    while(waited_ms <= timeout_ms)
    {
        MppFrame mpp_frame = nullptr;
        MPP_RET ret = mpi_->decode_get_frame(ctx_, &mpp_frame);

        if(ret != MPP_OK)
            return false;

        if(!mpp_frame)
        {
            usleep(1000);
            ++waited_ms;
            continue;
        }

        if(mpp_frame_get_info_change(mpp_frame))
        {
            printf(
                "MPP decoder info change: %dx%d stride=%dx%d\n",
                mpp_frame_get_width(mpp_frame),
                mpp_frame_get_height(mpp_frame),
                mpp_frame_get_hor_stride(mpp_frame),
                mpp_frame_get_ver_stride(mpp_frame));

            mpi_->control(ctx_, MPP_DEC_SET_EXT_BUF_GROUP, group_);
            mpp_buffer_group_limit_config(group_, 0, 24);
            mpi_->control(ctx_, MPP_DEC_SET_INFO_CHANGE_READY, nullptr);
            mpp_frame_deinit(&mpp_frame);
            continue;
        }

        if(mpp_frame_get_errinfo(mpp_frame) || mpp_frame_get_discard(mpp_frame))
        {
            printf("MPP decoder discarded an invalid frame\n");
            mpp_frame_deinit(&mpp_frame);
            continue;
        }

        current_frame_ = mpp_frame;
        frame.buffer = mpp_frame_get_buffer(current_frame_);
        frame.data = frame.buffer
            ? static_cast<uint8_t*>(mpp_buffer_get_ptr(frame.buffer))
            : nullptr;
        frame.width = mpp_frame_get_width(current_frame_);
        frame.height = mpp_frame_get_height(current_frame_);
        frame.hor_stride = mpp_frame_get_hor_stride(current_frame_);
        frame.ver_stride = mpp_frame_get_ver_stride(current_frame_);
        frame.pts = mpp_frame_get_pts(current_frame_);
        frame.eos = mpp_frame_get_eos(current_frame_) != 0;

        return frame.buffer || frame.eos;
    }

    return false;
}

void VideoDecoder::releaseFrame()
{
    if(current_frame_)
    {
        mpp_frame_deinit(&current_frame_);
        current_frame_ = nullptr;
    }
}
