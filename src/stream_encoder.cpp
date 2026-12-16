/*
 * MPP 编码端：配置 H.264、码率、帧率和 GOP，把 NV12 frame 编为 Annex-B packet。
 * 编码包复制到 EncodedPacket 后释放 MPP packet；本类同时提供 SPS/PPS 和请求 IDR 接口。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
// 教学重点：MPP Encoder 将 NV12 编为 H.264；IDR 携带 SPS/PPS 便于新播放器恢复。
#include "stream_encoder.h"

#include <stdio.h>

#include "mpp_meta.h"
#include "rk_mpi_cmd.h"
#include "rk_venc_cmd.h"
#include "rk_venc_rc.h"

/** @brief 构造尚未创建 MPP H.264 encoder context 的对象。 */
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

/**
 * @brief reset/destroy MPP context，并释放独立编码配置对象。
 *
 * context 可能仍引用输入帧和编码 packet，先 reset 可让 MPP 停止内部任务，再
 * destroy；config_ 由 mpp_enc_cfg_init 单独创建，最后 deinit。
 */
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

/**
 * @brief 按首个实际 NV12 帧初始化 MPP H.264 硬编码器。
 *
 * prep 参数描述有效尺寸和底层 stride；二者不能混用。rate control 使用 CBR，
 * 输入/输出 FPS 与真实视频节奏一致，GOP 设为约两秒。Baseline profile 关闭
 * CABAC/8x8 transform，便于 RTMP/VLC 广泛兼容。header mode 设为 EACH_IDR，
 * 每个 IDR 前重复 SPS/PPS，使网络中途加入的播放器可获得解码参数。
 *
 * @param width/height 图像有效区域。
 * @param hor_stride/ver_stride MppBuffer 的实际内存跨度。
 * @param fps 实际输入/输出名义帧率。
 * @return 所有 MPP 配置成功时为 true。
 */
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

    MPP_RET ret = mpp_create(&context_, &mpi_);//创建 MPP 上下文
    if(ret != MPP_OK)
    {
        printf("MPP encoder create failed: %d\n", ret);
        return false;
    }

    ret = mpp_init(context_, MPP_CTX_ENC, MPP_VIDEO_CodingAVC);//设置工作类型和编码格式
    if(ret != MPP_OK)
    {
        printf("MPP encoder init failed: %d\n", ret);
        return false;
    }

    ret = mpp_enc_cfg_init(&config_);// 创建配置对象
    if(ret != MPP_OK)
    {
        printf("MPP encoder config allocation failed: %d\n", ret);
        return false;
    }

    ret = mpi_->control(context_, MPP_ENC_GET_CFG, config_);// 获取当前编码器配置
    if(ret != MPP_OK)
    {
        printf("MPP encoder get config failed: %d\n", ret);
        return false;
    }

    // 按像素率给出简单可复现的目标码率，并为小分辨率设置下限。
    int bitrate = width_ * height_ * fps / 8;
    if(bitrate < 512000)
        bitrate = 512000;

    // 设置编码器参数
    // prep 使用 NV12(YUV420SP)；stride 来自 decoder/camera/画布真实 buffer。
    mpp_enc_cfg_set_s32(config_, "prep:width", width_);
    mpp_enc_cfg_set_s32(config_, "prep:height", height_);
    mpp_enc_cfg_set_s32(config_, "prep:hor_stride", hor_stride_);
    mpp_enc_cfg_set_s32(config_, "prep:ver_stride", ver_stride_);
    mpp_enc_cfg_set_s32(config_, "prep:format", MPP_FMT_YUV420SP);

    // CBR 让网络带宽更可控；fps_in/out 必须与实际生产节奏一致，不能靠虚假
    // 时间戳把低速处理伪装为高 FPS。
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

    ret = mpi_->control(context_, MPP_ENC_SET_CFG, config_);// 提交配置
    if(ret != MPP_OK)
    {
        printf("MPP encoder set config failed: %d\n", ret);
        return false;
    }

    // SPS（序列参数集）/PPS（图像参数集）描述分辨率和编码工具；每个 IDR
    // 重发它们可让重连后的 FLV/RTMP 客户端从关键帧独立恢复。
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

/**
 * @brief 同步取得 MPP 生成的 H.264 SPS/PPS codec header。
 * @param header 输出头字节；进入函数时清空。
 * @return 获得非空 header 时为 true。
 *
 * RtmpSink 在写 FLV header 前需要这份 extradata，因而必须在首帧推流前调用。
 */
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

/**
 * @brief 请求 MPP 把下一可编码帧生成为 IDR。
 * @return control 成功时为 true。
 *
 * IDR 会刷新旧 reference picture 依赖，是 RTMP 断线重连后播放器重新同步的
 * 边界；普通 P 帧即使数据正确，也无法在缺失参考帧时单独显示。
 */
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

/**
 * @brief 检查帧的有效尺寸和 stride 是否与已初始化 encoder 完全一致。
 *
 * MPP encoder 初始化后不能把不同内存布局的 buffer 当作原配置读取，否则可能
 * 读错 UV 平面或越界。网络分辨率变化应由上层重新初始化相应输出链路。
 */
bool StreamEncoder::matchesFrame(const VideoFrame& frame) const
{
    return initialized_ && frame.width == width_ && frame.height == height_ &&
           frame.hor_stride == hor_stride_ && frame.ver_stride == ver_stride_;
}

/**
 * @brief 把一帧 NV12 MppBuffer 提交给 MPP 并同步取出 H.264 packet。
 *
 * @param source_frame Overlay 副本、无检测透传帧或 Mosaic 画布。
 * @param output_pts 输出视频时间基中的单调 PTS。
 * @param output_packet 返回拥有自己 std::vector 数据的 H.264 packet。
 * @return 得到非空编码数据时为 true。
 *
 * 临时 MppFrame 只引用 source_frame.buffer；encode_put_frame 后销毁描述句柄，MPP
 * 内部负责完成本次硬件读取。输出 MppPacket 的数据立即复制到 vector，随后即可
 * deinit packet，不把 MPP 内部指针泄漏给 RTMP 线程。
 */
bool StreamEncoder::encode(
    const VideoFrame& source_frame,
    int64_t output_pts,
    EncodedPacket& output_packet)
{
    output_packet.data.clear();
    if(!initialized_ || !source_frame.buffer)
        return false;

    // 除 MPP 配置的 GOP 外显式周期请求 IDR，且保留现有首帧后请求行为；网络
    // 重连还会通过 requestIdr() 单独触发。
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

    // MppFrame 是描述符，不复制 NV12 数据；buffer 的引用生命周期必须覆盖
    // encode_put_frame 的硬件消费过程。
    mpp_frame_set_width(frame, width_);
    mpp_frame_set_height(frame, height_);
    mpp_frame_set_hor_stride(frame, hor_stride_);
    mpp_frame_set_ver_stride(frame, ver_stride_);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_pts(frame, output_pts);
    mpp_frame_set_buffer(frame, source_frame.buffer);// 设置输入图像对应的 MppBuffer

    ret = mpi_->encode_put_frame(context_, frame);//将图像送入编码器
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

    uint8_t* data = static_cast<uint8_t*>(mpp_packet_get_pos(packet));//获取码流数据
    size_t size = mpp_packet_get_length(packet);
    output_packet.data.assign(data, data + size);
    output_packet.pts = output_pts;
    output_packet.dts = output_pts;

    // 优先读取 MPP packet meta 判断是否 intra，而不是仅凭请求时刻猜测。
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
