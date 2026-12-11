/*
 * V4L2 输入端：使用多平面 capture API 配置 NV12，申请并 mmap 驱动采集缓冲区。
 * 取帧时复制到独立 MPP buffer，再 QBUF 归还驱动，向上层返回 VideoFrame。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
#include "camera_video_source.h"
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace
{
/**
 * @brief 执行一个可被信号安全打断的 V4L2 ioctl。
 *
 * ioctl 返回 EINTR 只说明系统调用被信号临时中断，并不代表摄像头故障，因此
 * 需要重试；其他错误原样返回给调用者处理。
 *
 * @param fd 已打开的 V4L2 设备描述符。
 * @param request VIDIOC_* 请求编号。
 * @param arg 对应请求的数据结构。
 * @return ioctl 最终成功时为 true，否则为 false。
 */
bool xioctl(int fd, unsigned long request, void* arg)
{
    int ret;
    do
    {
        ret = ioctl(fd, request, arg);
    }
    while(ret < 0 && errno == EINTR);
    return ret == 0;
}
}

/**
 * @brief 构造一个尚未打开设备的摄像头输入源。
 *
 * 构造阶段只建立可安全析构的空状态；设备 fd、驱动 MMAP buffer 和 MPP DMA
 * group 都由 open() 创建，失败时也能统一交给 close() 逆序清理。
 */
CameraVideoSource::CameraVideoSource()
    : fd_(-1), width_(0), height_(0), fps_(0), bytes_per_line_(0),
      size_image_(0), group_(nullptr)
{
}

/**
 * @brief 关闭摄像头并释放本对象拥有的全部资源。
 *
 * 析构调用 close()，使正常退出和 open() 中途失败都走同一清理路径。
 */
CameraVideoSource::~CameraVideoSource()
{
    close();
}

/**
 * @brief 建立 V4L2 MPLANE + MMAP 的 NV12 摄像头采集链路。
 *
 * 工作流程：
 * 1. 打开设备并通过 QUERYCAP 确认支持多平面采集和流式 I/O；
 * 2. 用 S_FMT 请求 NV12、宽高，并读取驱动最终接受的 stride/sizeimage；
 * 3. REQBUFS 申请驱动采集队列，逐个 QUERYBUF、mmap、QBUF；
 * 4. 创建供异步 Pipeline 使用的 MPP DMA buffer group；
 * 5. STREAMON 后由驱动开始填充已经入队的 buffer。
 *
 * MPLANE（multi-planar API）通过 v4l2_plane 描述每个 plane。当前设备的 NV12
 * 仍放在一个 plane 中，但 rkisp 节点要求使用 VIDEO_CAPTURE_MPLANE 接口。
 *
 * @param device 摄像头节点，例如 /dev/video0。
 * @param width 请求的有效宽度。
 * @param height 请求的有效高度。
 * @param fps Pipeline 使用的采集/编码帧率。
 * @param stream_name 日志前缀，用于多路环境定位设备。
 * @return 所有步骤成功并启动采集时为 true；任一步失败都会清理并返回 false。
 */
bool CameraVideoSource::open(
    const std::string& device,
    int width,
    int height,
    int fps,
    const char* stream_name)
{
    close();
    name_ = stream_name;

    // 第 1 步：以非阻塞方式打开设备。非阻塞 fd 配合 readFrame() 中的 poll，
    // 既能设置帧等待超时，也能让 Pipeline 周期性响应退出请求。
    fd_ = ::open(device.c_str(), O_RDWR | O_NONBLOCK);
    if(fd_ < 0)
    {
        printf("[%s] V4L2 open failed: %s\n", name_.c_str(), device.c_str());
        return false;
    }

    // 第 2 步：确认设备支持 MPLANE capture 和 STREAMING。后者是 MMAP 队列式
    // 采集的前提；不满足能力时不能继续发送后续 VIDIOC 请求。
    v4l2_capability cap = {};
    if(!xioctl(fd_, VIDIOC_QUERYCAP, &cap) ||
       !(cap.device_caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) ||
       !(cap.device_caps & V4L2_CAP_STREAMING))
    {
        printf("[%s] V4L2 MPLANE capture is unavailable\n", name_.c_str());
        close();
        return false;
    }

    // 第 3 步：请求 NV12。NV12 由全尺寸 Y 平面和半尺寸交错 UV 平面组成，
    // 是 MPP、RGA 和编码器都能直接处理的格式，避免摄像头入口做色彩转换。
    v4l2_format fmt = {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    fmt.fmt.pix_mp.num_planes = 1;
    if(!xioctl(fd_, VIDIOC_S_FMT, &fmt) ||
       fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12 ||
       fmt.fmt.pix_mp.num_planes != 1)
    {
        printf("[%s] V4L2 NV12 S_FMT failed\n", name_.c_str());
        close();
        return false;
    }

    // 驱动可根据硬件对齐要求修正宽高和 bytesperline。stride 不能假定等于 width，
    // 后续复制、RGA 和 MPP 都必须沿用驱动返回的真实内存布局。
    width_ = fmt.fmt.pix_mp.width;
    height_ = fmt.fmt.pix_mp.height;
    bytes_per_line_ = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;//stride,一行占的的实际字节，有效width+填充
    size_image_ = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    fps_ = fps;

    // 第 4 步：向驱动申请循环采集 buffer。MMAP 只建立用户空间映射，实际内存
    // 仍归驱动管理；至少两块 buffer 才能在应用读一帧时继续采集下一帧。
    v4l2_requestbuffers req = {};
    req.type = fmt.type;
    req.memory = V4L2_MEMORY_MMAP;
    req.count = 4;
    if(!xioctl(fd_, VIDIOC_REQBUFS, &req) || req.count < 2)
    {
        printf("[%s] V4L2 REQBUFS failed\n", name_.c_str());
        close();
        return false;
    }

    for(unsigned i = 0; i < req.count; ++i)
    {
        v4l2_buffer b = {};
        v4l2_plane p = {};
        b.type = fmt.type;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        b.length = 1;
        b.m.planes = &p;

        // QUERYBUF 给出驱动内存的 offset/length；mmap 后 CPU 才能复制像素。
        if(!xioctl(fd_, VIDIOC_QUERYBUF, &b))
        {
            close();
            return false;
        }
        //把驱动内存映射到用户空间：
        Buffer out = {
            mmap(nullptr, p.length, PROT_READ | PROT_WRITE,
                 MAP_SHARED, fd_, p.m.mem_offset),
            p.length
        };
        if(out.data == MAP_FAILED)
        {
            close();
            return false;
        }
        buffers_.push_back(out);

        // QBUF 把空 buffer 交给驱动采集队列；STREAMON 后驱动会依次填充它们。
        if(!xioctl(fd_, VIDIOC_QBUF, &b))
        {
            close();
            return false;
        }
    }

    // 第 5 步：建立应用拥有的 DMA32 buffer group。DMA 允许 RGA/MPP/NPU 相关
    // 硬件访问同一块物理内存；ION 仅作为旧平台兼容回退。
    MppBufferType type = static_cast<MppBufferType>(
        MPP_BUFFER_TYPE_DMA_HEAP | MPP_BUFFER_FLAGS_DMA32);
    if(mpp_buffer_group_get_internal(&group_, type) != MPP_OK &&
       mpp_buffer_group_get_internal(&group_, MPP_BUFFER_TYPE_ION) != MPP_OK)
    {
        close();
        return false;
    }

    // 第 6 步：所有 buffer 已入队、映射和下游内存组均就绪后再启动数据流。
    v4l2_buf_type type_capture = static_cast<v4l2_buf_type>(fmt.type);
    if(!xioctl(fd_, VIDIOC_STREAMON, &type_capture))
    {
        close();
        return false;
    }

    printf("[%s] V4L2 camera opened: %dx%d NV12 @ %d fps\n",
           name_.c_str(), width_, height_, fps_);
    return true;
}

/**
 * @brief 从 V4L2 摄像头读取一帧 NV12，并复制到应用拥有的 MPP DMA buffer。
 *
 * 工作流程：poll 等待 → DQBUF 取得已完成 buffer → 按 stride 复制 Y/UV →
 * 填写 VideoFrame/PTS → QBUF 归还驱动。DQBUF 到 QBUF 之间 buffer 暂由应用
 * 持有；QBUF 后驱动可能马上覆盖它，所以不能把 MMAP 指针直接送进异步队列。
 *
 * @param frame 输出帧。成功时其 MppBuffer 初始引用交给调用方管理。
 * @param timeout_ms 等待可读事件的最长毫秒数。
 * @return 成功获得完整帧为 true；超时、ioctl 或内存错误为 false。
 */
bool CameraVideoSource::readFrame(VideoFrame& frame, int timeout_ms)
{
    // 第 1 步：使用 poll 等待驱动的已完成队列可读。poll 允许设置超时
    pollfd p = {fd_, POLLIN, 0};
    if(poll(&p, 1, timeout_ms) <= 0)//超时或错误
        return false;

    // 第 2 步：DQBUF 从驱动的“已完成队列”取出一块 buffer。直到重新 QBUF 前，
    // 驱动不会再写这块内存，应用可以安全读取其中的 NV12。
    v4l2_buffer b = {};
    v4l2_plane plane = {};
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    b.memory = V4L2_MEMORY_MMAP;
    b.length = 1;
    b.m.planes = &plane;
    if(!xioctl(fd_, VIDIOC_DQBUF, &b))
        return false;

    // 第 3 步：申请 MPP buffer，将摄像头采集buffer复制到mpp buffer中
    MppBuffer buffer = nullptr;
    const size_t dst_size = static_cast<size_t>(bytes_per_line_) * height_ * 3 / 2;
    bool ok = mpp_buffer_get(group_, &buffer, dst_size) == MPP_OK; //申请一块 MPP DMA buffer
    if(ok)
    {
        uint8_t* dst = static_cast<uint8_t*>(mpp_buffer_get_ptr(buffer));//拿到mpp buffer的CPU虚拟地址
        const uint8_t* src = static_cast<const uint8_t*>(buffers_[b.index].data);
        //复制Y平面 逐行复制，每行只复制 width_ 个有效像素
        for(int y = 0; y < height_; ++y)
            memcpy(dst + y * bytes_per_line_, src + y * bytes_per_line_, width_);
        //复制 UV 平面,UV 平面紧跟在 Y 平面之后,高度是 height_ / 2
            const size_t uv_src = static_cast<size_t>(bytes_per_line_) * height_;
        for(int y = 0; y < height_ / 2; ++y)
            memcpy(dst + uv_src + y * bytes_per_line_,
                   src + uv_src + y * bytes_per_line_, width_);
        frame = {buffer, static_cast<uint8_t*>(mpp_buffer_get_ptr(buffer)), width_, height_,
                 bytes_per_line_, height_, static_cast<int64_t>(b.timestamp.tv_sec) * 1000 +
                 b.timestamp.tv_usec / 1000, false};
    }

    // 第 4 步：无论后续复制是否成功，都应尽快 QBUF，把采集槽位归还给驱动。
    // 若 QBUF 失败则本次读取也视为失败，因为驱动队列已经不再可靠。
    if(!xioctl(fd_, VIDIOC_QBUF, &b))
        ok = false;
    if(!ok && buffer)//失败时释放 MPP buffer
        mpp_buffer_put(buffer);
    return ok;
}

/**
 * @brief 按建立顺序的逆序关闭完整 V4L2 摄像头生命周期。
 *
 * STREAMOFF 先让驱动停止 DMA 写入；随后 munmap 每个 QUERYBUF 映射，释放应用
 * MPP group，最后关闭设备 fd。函数允许重复调用，便于析构和 open() 错误路径复用。
 */
void CameraVideoSource::close()
{
    // 第 1 步：先停流，避免解除映射时硬件仍在向 buffer 写入。
    if(fd_ >= 0)
    {
        v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        ioctl(fd_, VIDIOC_STREAMOFF, &t);
    }

    // 第 2 步：解除所有由 QUERYBUF 得到的用户空间映射。
    for(size_t i = 0; i < buffers_.size(); ++i)
    {
        if(buffers_[i].data && buffers_[i].data != MAP_FAILED)
            munmap(buffers_[i].data, buffers_[i].length);
    }
    buffers_.clear();

    // 第 3 步：释放 MPP buffer group。
    if(group_)
        mpp_buffer_group_put(group_);
    group_ = nullptr;

    // 第 4 步：最后关闭设备；fd_ 复位让重复 close() 成为安全空操作。
    if(fd_ >= 0)
        ::close(fd_);
    fd_ = -1;
}
