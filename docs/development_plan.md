# RK3568 AI Video Project Development Plan

## Project Name

基于 RK3568 的多路音视频实时 AI 分析与低延迟推流系统

## Project Goal

构建一个运行于 RK3568 边缘设备上的多路音视频 AI 分析系统，体现 Linux
C++、多线程并发、音视频处理、异构计算和实时性能优化能力。

## Final Pipeline

RTSP / MP4 ↓ FFmpeg Demux ↓ MPP Decode ↓ RGA Resize / Format Convert ↓
RKNN NPU Inference ↓ Result Fusion / Overlay ↓ MPP Encode ↓ RTMP Push

## Development Principle

-   先能跑，再工程化
-   先测量，再优化
-   每个阶段通过验收后进入下一阶段

## Development Stages

### S0 Environment and Baseline

目标： - 确认开发环境稳定 - 验证 MPP、RGA、RKNN 基础能力 -
建立可复现编译和运行流程

状态： 已完成。

### S1 Single Pipeline Engineering

目标： 完成单路完整链路：

输入 ↓ 解码 ↓ 预处理 ↓ RKNN推理 ↓ 结果输出 ↓ 编码 ↓ 推流

任务： - FFmpeg输入模块 - MPP Decoder封装 - RGA Processor封装 - RKNN
Engine封装 - YOLO后处理 - Encoder和RTMP Sink封装 - StreamPipeline设计

### S2 Frame Lifecycle

目标： 明确Frame生命周期、所有权和数据复制。

关注： - 创建者 - 释放者 - memcpy位置 - 跨线程传递

### S3 Multi Stream

目标： 从单路扩展到多路，并测试系统容量边界。

关注： - Pipeline Manager - Inference Scheduler - NPU Worker

### S4 Backpressure

目标： 解决输入速度超过处理速度导致的延迟增长。

实现： - BoundedQueue - 丢帧策略 - 队列监控

### S5 Metrics

建立性能指标：

-   FPS
-   Queue Depth
-   Drop Rate
-   Decode latency
-   Preprocess latency
-   Inference latency
-   Encode latency
-   E2E latency
-   P50/P95/P99
-   CPU
-   RSS

### S6-S10

后续包括：

-   MPP/RGA/RKNN数据通路优化
-   Reduced-Copy
-   NPU调度
-   流媒体容错
-   perf/ftrace性能定位
-   长时间稳定性测试

## Final Acceptance

最终要求：

-   完整硬件解码→NPU→硬件编码链路
-   多路稳定运行
-   有Backpressure实验数据
-   有性能Benchmark
-   有问题定位和优化记录
-   README完整
-   所有简历数据可复现
