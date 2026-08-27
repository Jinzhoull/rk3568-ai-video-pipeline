# RK3568 AI Video MVP Development Plan


## 当前目标

快速完成RK3568单路AI视频系统MVP。

原则：

先跑通，再工程化。


## 阶段1：完整单路链路


目标：

MP4/RTSP
 ↓
FFmpeg
 ↓
MPP Decode
 ↓
RGA
 ↓
RKNN
 ↓
MPP Encode
 ↓
RTMP


任务：

1. FFmpeg输入
2. MPP解码
3. RGA预处理
4. RKNN推理
5. MPP编码
6. RTMP推流


验收：

RK3568实际运行。


---

## 阶段2：工程化封装


目标：

把能运行代码整理成模块。


包括：

VideoSource

MppDecoder

RgaProcessor

RknnEngine

MppEncoder

StreamPipeline


---

## 阶段3：多路并发


目标：

支持多个视频Pipeline。


包括：

Pipeline Manager

多路调度

异常隔离


---

## 阶段4：性能优化


包括：

Frame管理

减少copy

BoundedQueue

Backpressure


---

## 阶段5：最终展示


包括：

性能测试

稳定性测试

README

简历数据
