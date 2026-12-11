/*
 * MPP 解码端：创建 H.264 decoder，送入压缩包，取出 NV12 帧视图。
 * 当前 MppFrame 由 releaseFrame 清理；跨线程使用的底层 buffer 由 ManagedVideoFrame 持有。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
// 教学重点：MPP 将 H.264 packet 变成带 MppBuffer 的 NV12 帧；解码参考帧只读。
#include "video_decoder.h"

#include <stdio.h>
#include <unistd.h>

#include "mpp_err.h"
#include "rk_mpi_cmd.h"

/** @brief 构造尚未创建 MPP context 的解码器。 */
VideoDecoder::VideoDecoder()
    : ctx_(nullptr),
      mpi_(nullptr),
      group_(nullptr),
      current_frame_(nullptr)
{
}

/** @brief 释放当前输出帧和全部 MPP 解码资源。 */
VideoDecoder::~VideoDecoder()
{
    deinit();
}

/**
 * @brief 按资源依赖顺序销毁 MPP 解码器。
 *
 * current_frame_ 属于 decoder 输出队列，必须先归还；随后 reset/destroy context，
 * 最后释放外部 buffer group。函数供析构、init 前清理和 RTSP reset 复用。
 */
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

/**
 * @brief 创建并初始化 Rockchip MPP H.264 硬解码 context。
 *
 * parser split mode 允许 MPP 从 Annex-B 字节流识别帧边界。输出 buffer 优先从
 * DMA32 heap 分配，使 RGA 能直接导入其 fd；不可用时回退到 ION。分辨率相关的
 * buffer 大小要等首个 info_change 帧到来后才能交给 MPP。
 *
 * @return context、parser 和 buffer group 都可用时为 true。
 */
bool VideoDecoder::init()
{
    deinit();

    MPP_RET ret = mpp_create(&ctx_, &mpi_);
    if(ret != MPP_OK)
    {
        printf("MPP decoder create failed: %d\n", ret);
        return false;
    }

    // MPP parser 会按 H.264 start code 拆分 VideoSource 提供的 Annex-B 数据。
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

    // 创建一个 MPP 内部的内存组，并指定该组使用 DMA-Heap 作为分配器
    //且分配的内存必须位于 32 位 DMA 可寻址范围内。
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

/**
 * @brief RTSP 重连后彻底重建解码器状态。
 *
 * 新连接可能从不同 GOP 位置开始，旧 H.264 reference frame、SPS/PPS 和 parser
 * 缓存都不能继续复用；destroy+init 比只清 packet 队列更可靠。
 */
bool VideoDecoder::reset()
{
    printf("MPP decoder resetting for RTSP reconnect\n");
    deinit();
    return init();
}

/**
 * @brief 把一份压缩 H.264 数据送入 MPP 输入队列。
 * @param data/size VideoSource 输出的 Annex-B packet 及长度。
 * @param pts/dts 归一化后的显示/解码时间戳。
 * @return Accepted 表示接收；Retry 表示内部 buffer 满、应先取帧再重试；
 * Failed 表示不可恢复错误。
 *
 * MppPacket 这里只包装调用方内存，在 decode_put_packet 返回后立即销毁 wrapper；
 * MPP 已在调用内部完成所需的数据接管。
 */
DecoderSendStatus VideoDecoder::sendPacket(
    const uint8_t* data,
    int size,
    int64_t pts,
    int64_t dts)
{
    MppPacket packet = nullptr;

    if(mpp_packet_init(&packet, const_cast<uint8_t*>(data), size) != MPP_OK)
        return DecoderSendStatus::Failed;

    mpp_packet_set_pts(packet, pts);//设置时间戳
    mpp_packet_set_dts(packet, dts);

    MPP_RET ret = mpi_->decode_put_packet(ctx_, packet);//送进 MPP 输入队列

    mpp_packet_deinit(&packet);

    // 输入队列满，返回重试
    if(ret == MPP_ERR_BUFFER_FULL)
        return DecoderSendStatus::Retry;

    if(ret != MPP_OK)
    {
        printf("MPP decoder send packet failed: %d\n", ret);
        return DecoderSendStatus::Failed;
    }

    return DecoderSendStatus::Accepted;
}

/**
 * @brief 发送空的 EOS packet，通知 MPP 排空内部仍可输出的帧。
 * @return MPP 接受 EOS 时为 true。
 */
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

/**
 * @brief 从 MPP 输出端轮询一帧有效 NV12 图像。
 *
 * MppFrame 是图像描述句柄，内部 MppBuffer 才保存 DMA 像素。info_change 不是
 * 普通视频帧，而是 MPP 通知分辨率/stride 已确定；此时把外部 group 交给 decoder，
 * 配置数量上限并回复 READY。正常帧只作为只读 reference frame 交给上层，调用方
 * 若跨 releaseFrame() 使用，必须先构造 ManagedVideoFrame 增加 buffer 引用。
 *
 * @param frame 输出轻量帧视图。
 * @param timeout_ms 没有输出时最多轮询的毫秒数。
 * @return 得到普通 buffer 或 EOS 帧时为 true，超时/MPP 错误时为 false。
 */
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

        // 首次解码或分辨率变化时，MPP 要求应用配置外部 buffer group 后确认。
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

        // current_frame_ 的 MppFrame 句柄由本类持有到下一次 get/release；frame
        // 本身不拥有引用，因此 StreamPipeline 入队前会建立 ManagedVideoFrame。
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

/**
 * @brief 归还当前 MppFrame 句柄给 MPP。
 *
 * deinit MppFrame 会减少 decoder 对输出 frame 的持有，但已经由
 * ManagedVideoFrame 增加的 MppBuffer 引用仍然有效，直到各消费线程析构它们。
 */
void VideoDecoder::releaseFrame()
{
    if(current_frame_)
    {
        mpp_frame_deinit(&current_frame_);
        current_frame_ = nullptr;
    }
}
