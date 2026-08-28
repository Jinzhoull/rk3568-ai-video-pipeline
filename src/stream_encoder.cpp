#include "stream_encoder.h"

#include <stdio.h>

#include "mpp_meta.h"
#include "rk_mpi_cmd.h"
#include "rk_venc_cmd.h"
#include "rk_venc_rc.h"

StreamEncoder::StreamEncoder()
    : context_(nullptr),
      mpi_(nullptr),
      config_(nullptr),
      width_(0),
      height_(0),
      hor_stride_(0),
      ver_stride_(0),
      fps_(0),
      frame_index_(0),
      last_idr_pts_(-1),
      initialized_(false)
{
}

StreamEncoder::~StreamEncoder()
{
    if(context_)
    {
        if(mpi_)
            mpi_->reset(context_);
        mpp_destroy(context_);
    }

    if(config_)
        mpp_enc_cfg_deinit(config_);
}

bool StreamEncoder::init(
    int width,
    int height,
    int hor_stride,
    int ver_stride,
    int fps)
{
    width_ = width;
    height_ = height;
    hor_stride_ = hor_stride;
    ver_stride_ = ver_stride;
    fps_ = fps;

    MPP_RET ret = mpp_create(&context_, &mpi_);
    if(ret != MPP_OK)
    {
        printf("MPP encoder create failed: %d\n", ret);
        return false;
    }

    ret = mpp_init(context_, MPP_CTX_ENC, MPP_VIDEO_CodingAVC);
    if(ret != MPP_OK)
    {
        printf("MPP encoder init failed: %d\n", ret);
        return false;
    }

    ret = mpp_enc_cfg_init(&config_);
    if(ret != MPP_OK)
    {
        printf("MPP encoder config allocation failed: %d\n", ret);
        return false;
    }

    ret = mpi_->control(context_, MPP_ENC_GET_CFG, config_);
    if(ret != MPP_OK)
    {
        printf("MPP encoder get config failed: %d\n", ret);
        return false;
    }

    int bitrate = width_ * height_ * fps / 8;
    if(bitrate < 512000)
        bitrate = 512000;

    mpp_enc_cfg_set_s32(config_, "prep:width", width_);
    mpp_enc_cfg_set_s32(config_, "prep:height", height_);
    mpp_enc_cfg_set_s32(config_, "prep:hor_stride", hor_stride_);
    mpp_enc_cfg_set_s32(config_, "prep:ver_stride", ver_stride_);
    mpp_enc_cfg_set_s32(config_, "prep:format", MPP_FMT_YUV420SP);

    mpp_enc_cfg_set_s32(config_, "rc:mode", MPP_ENC_RC_MODE_CBR);
    mpp_enc_cfg_set_s32(config_, "rc:fps_in_flex", 1);
    mpp_enc_cfg_set_s32(config_, "rc:fps_in_num", fps);
    mpp_enc_cfg_set_s32(config_, "rc:fps_in_denorm", 1);
    mpp_enc_cfg_set_s32(config_, "rc:fps_out_flex", 1);
    mpp_enc_cfg_set_s32(config_, "rc:fps_out_num", fps);
    mpp_enc_cfg_set_s32(config_, "rc:fps_out_denorm", 1);
    mpp_enc_cfg_set_s32(config_, "rc:bps_target", bitrate);
    mpp_enc_cfg_set_s32(config_, "rc:bps_max", bitrate * 17 / 16);
    mpp_enc_cfg_set_s32(config_, "rc:bps_min", bitrate * 15 / 16);
    mpp_enc_cfg_set_s32(config_, "rc:gop", fps * 2);
    mpp_enc_cfg_set_s32(config_, "rc:qp_init", -1);
    mpp_enc_cfg_set_s32(config_, "rc:qp_max", 51);
    mpp_enc_cfg_set_s32(config_, "rc:qp_min", 10);
    mpp_enc_cfg_set_s32(config_, "rc:qp_max_i", 51);
    mpp_enc_cfg_set_s32(config_, "rc:qp_min_i", 10);
    mpp_enc_cfg_set_s32(config_, "rc:qp_ip", 2);

    mpp_enc_cfg_set_s32(config_, "codec:type", MPP_VIDEO_CodingAVC);
    mpp_enc_cfg_set_s32(config_, "h264:profile", 66);
    mpp_enc_cfg_set_s32(config_, "h264:level", 31);
    mpp_enc_cfg_set_s32(config_, "h264:cabac_en", 0);
    mpp_enc_cfg_set_s32(config_, "h264:cabac_idc", 0);
    mpp_enc_cfg_set_s32(config_, "h264:trans8x8", 0);

    ret = mpi_->control(context_, MPP_ENC_SET_CFG, config_);
    if(ret != MPP_OK)
    {
        printf("MPP encoder set config failed: %d\n", ret);
        return false;
    }

    MppEncHeaderMode header_mode = MPP_ENC_HEADER_MODE_EACH_IDR;
    ret = mpi_->control(context_, MPP_ENC_SET_HEADER_MODE, &header_mode);
    if(ret != MPP_OK)
    {
        printf("MPP encoder header mode failed: %d\n", ret);
        return false;
    }

    initialized_ = true;
    printf(
        "MPP encoder initialized: H.264 %dx%d @ %d fps, bitrate=%d\n",
        width_, height_, fps, bitrate);
    return true;
}

bool StreamEncoder::getHeader(std::vector<uint8_t>& header)
{
    header.clear();
    if(!initialized_)
        return false;

    std::vector<uint8_t> storage(64 * 1024);
    MppPacket packet = nullptr;
    MPP_RET ret = mpp_packet_init(&packet, storage.data(), storage.size());
    if(ret != MPP_OK)
        return false;

    mpp_packet_set_length(packet, 0);
    ret = mpi_->control(context_, MPP_ENC_GET_HDR_SYNC, packet);
    if(ret == MPP_OK)
    {
        uint8_t* data = static_cast<uint8_t*>(mpp_packet_get_pos(packet));
        size_t size = mpp_packet_get_length(packet);
        header.assign(data, data + size);
    }

    mpp_packet_deinit(&packet);

    if(ret != MPP_OK || header.empty())
    {
        printf("MPP encoder get SPS/PPS failed: %d\n", ret);
        return false;
    }

    printf("MPP encoder SPS/PPS size: %zu bytes\n", header.size());
    return true;
}

bool StreamEncoder::requestIdr()
{
    if(!initialized_)
        return false;

    MPP_RET ret = mpi_->control(context_, MPP_ENC_SET_IDR_FRAME, nullptr);
    if(ret != MPP_OK)
    {
        printf("MPP encoder IDR request failed: %d\n", ret);
        return false;
    }

    return true;
}

bool StreamEncoder::matchesFrame(const VideoFrame& frame) const
{
    return initialized_ && frame.width == width_ && frame.height == height_ &&
           frame.hor_stride == hor_stride_ && frame.ver_stride == ver_stride_;
}

bool StreamEncoder::encode(
    const VideoFrame& source_frame,
    int64_t output_pts,
    EncodedPacket& output_packet)
{
    output_packet.data.clear();
    if(!initialized_ || !source_frame.buffer)
        return false;

    const bool request_idr = frame_index_ == 1 ||
        (frame_index_ > 0 && frame_index_ % (fps_ * 2) == 0);
    if(request_idr)
    {
        if(!requestIdr())
            return false;
    }

    MppFrame frame = nullptr;
    MPP_RET ret = mpp_frame_init(&frame);
    if(ret != MPP_OK)
        return false;

    mpp_frame_set_width(frame, width_);
    mpp_frame_set_height(frame, height_);
    mpp_frame_set_hor_stride(frame, hor_stride_);
    mpp_frame_set_ver_stride(frame, ver_stride_);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_pts(frame, output_pts);
    mpp_frame_set_buffer(frame, source_frame.buffer);

    ret = mpi_->encode_put_frame(context_, frame);
    mpp_frame_deinit(&frame);
    if(ret != MPP_OK)
    {
        printf("MPP encoder put frame failed: %d\n", ret);
        return false;
    }

    MppPacket packet = nullptr;
    ret = mpi_->encode_get_packet(context_, &packet);
    if(ret != MPP_OK || !packet)
    {
        printf("MPP encoder get packet failed: %d\n", ret);
        return false;
    }

    uint8_t* data = static_cast<uint8_t*>(mpp_packet_get_pos(packet));
    size_t size = mpp_packet_get_length(packet);
    output_packet.data.assign(data, data + size);
    output_packet.pts = output_pts;
    output_packet.dts = output_pts;

    RK_S32 is_intra = frame_index_ == 0;
    MppMeta meta = mpp_packet_get_meta(packet);
    if(meta)
        mpp_meta_get_s32(meta, KEY_OUTPUT_INTRA, &is_intra);
    output_packet.key_frame = is_intra != 0;
    if(output_packet.key_frame)
        last_idr_pts_ = output_pts;

    ++frame_index_;
    mpp_packet_deinit(&packet);

    return !output_packet.data.empty();
}
