#include "camera_video_source.h"
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace { bool xioctl(int fd, unsigned long request, void* arg) { int ret; do ret = ioctl(fd, request, arg); while(ret < 0 && errno == EINTR); return ret == 0; } }
CameraVideoSource::CameraVideoSource() : fd_(-1), width_(0), height_(0), fps_(0), bytes_per_line_(0), size_image_(0), group_(nullptr) {}
CameraVideoSource::~CameraVideoSource() { close(); }
bool CameraVideoSource::open(const std::string& device, int width, int height, int fps, const char* stream_name) {
    close(); name_ = stream_name; fd_ = ::open(device.c_str(), O_RDWR | O_NONBLOCK); if(fd_ < 0) { printf("[%s] V4L2 open failed: %s\n", name_.c_str(), device.c_str()); return false; }
    v4l2_capability cap = {}; if(!xioctl(fd_, VIDIOC_QUERYCAP, &cap) || !(cap.device_caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) || !(cap.device_caps & V4L2_CAP_STREAMING)) { printf("[%s] V4L2 MPLANE capture is unavailable\n", name_.c_str()); close(); return false; }
    v4l2_format fmt = {}; fmt.type=V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE; fmt.fmt.pix_mp.width=width; fmt.fmt.pix_mp.height=height; fmt.fmt.pix_mp.pixelformat=V4L2_PIX_FMT_NV12; fmt.fmt.pix_mp.field=V4L2_FIELD_NONE; fmt.fmt.pix_mp.num_planes=1;
    if(!xioctl(fd_, VIDIOC_S_FMT, &fmt) || fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12 || fmt.fmt.pix_mp.num_planes != 1) { printf("[%s] V4L2 NV12 S_FMT failed\n", name_.c_str()); close(); return false; }
    width_=fmt.fmt.pix_mp.width; height_=fmt.fmt.pix_mp.height; bytes_per_line_=fmt.fmt.pix_mp.plane_fmt[0].bytesperline; size_image_=fmt.fmt.pix_mp.plane_fmt[0].sizeimage; fps_=fps;
    v4l2_requestbuffers req = {}; req.type=fmt.type; req.memory=V4L2_MEMORY_MMAP; req.count=4; if(!xioctl(fd_, VIDIOC_REQBUFS, &req) || req.count < 2) { printf("[%s] V4L2 REQBUFS failed\n", name_.c_str()); close(); return false; }
    for(unsigned i=0;i<req.count;++i) { v4l2_buffer b={}; v4l2_plane p={}; b.type=fmt.type;b.memory=V4L2_MEMORY_MMAP;b.index=i;b.length=1;b.m.planes=&p; if(!xioctl(fd_,VIDIOC_QUERYBUF,&b)) { close(); return false; } Buffer out={mmap(nullptr,p.length,PROT_READ|PROT_WRITE,MAP_SHARED,fd_,p.m.mem_offset),p.length}; if(out.data==MAP_FAILED) { close(); return false; } buffers_.push_back(out); if(!xioctl(fd_,VIDIOC_QBUF,&b)) { close(); return false; } }
    MppBufferType type=static_cast<MppBufferType>(MPP_BUFFER_TYPE_DMA_HEAP|MPP_BUFFER_FLAGS_DMA32); if(mpp_buffer_group_get_internal(&group_,type)!=MPP_OK && mpp_buffer_group_get_internal(&group_,MPP_BUFFER_TYPE_ION)!=MPP_OK) { close(); return false; }
    v4l2_buf_type type_capture=static_cast<v4l2_buf_type>(fmt.type); if(!xioctl(fd_,VIDIOC_STREAMON,&type_capture)) { close(); return false; } printf("[%s] V4L2 camera opened: %dx%d NV12 @ %d fps\n", name_.c_str(),width_,height_,fps_); return true;
}
bool CameraVideoSource::readFrame(VideoFrame& frame, int timeout_ms) { pollfd p={fd_,POLLIN,0}; if(poll(&p,1,timeout_ms)<=0) return false; v4l2_buffer b={};v4l2_plane plane={};b.type=V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;b.memory=V4L2_MEMORY_MMAP;b.length=1;b.m.planes=&plane; if(!xioctl(fd_,VIDIOC_DQBUF,&b)) return false; MppBuffer buffer=nullptr; const size_t dst_size=static_cast<size_t>(bytes_per_line_)*height_*3/2; bool ok=mpp_buffer_get(group_,&buffer,dst_size)==MPP_OK; if(ok) { uint8_t* dst=static_cast<uint8_t*>(mpp_buffer_get_ptr(buffer)); const uint8_t* src=static_cast<const uint8_t*>(buffers_[b.index].data); for(int y=0;y<height_;++y) memcpy(dst+y*bytes_per_line_,src+y*bytes_per_line_,width_); const size_t uv_src=static_cast<size_t>(bytes_per_line_)*height_; for(int y=0;y<height_/2;++y) memcpy(dst+uv_src+y*bytes_per_line_,src+uv_src+y*bytes_per_line_,width_); frame={buffer,static_cast<uint8_t*>(mpp_buffer_get_ptr(buffer)),width_,height_,bytes_per_line_,height_,static_cast<int64_t>(b.timestamp.tv_sec)*1000+b.timestamp.tv_usec/1000,false}; } if(!xioctl(fd_,VIDIOC_QBUF,&b)) ok=false; if(!ok && buffer) mpp_buffer_put(buffer); return ok; }
void CameraVideoSource::close() { if(fd_>=0) { v4l2_buf_type t=V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE; ioctl(fd_,VIDIOC_STREAMOFF,&t); } for(size_t i=0;i<buffers_.size();++i) if(buffers_[i].data && buffers_[i].data!=MAP_FAILED) munmap(buffers_[i].data,buffers_[i].length); buffers_.clear(); if(group_) mpp_buffer_group_put(group_);group_=nullptr; if(fd_>=0) ::close(fd_);fd_=-1; }
