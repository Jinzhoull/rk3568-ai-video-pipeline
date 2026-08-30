# 面试说明笔记

本文件用于项目作者准备面试，不作为 README 首页内容。数值均引用项目已有 RK3568 实测；
回答应结合自己实际负责的设计、调试和验证工作展开。

## 30 秒项目介绍

我在真实 RK3568 开发板上完成了一个 C++ 多路 AI 视频分析 Pipeline。输入可以是 H.264 的
RTSP 或 MP4，FFmpeg 负责 Demux 和 Annex-B 转换，MPP 负责 H.264 硬解/硬编，RGA 完成
预处理，RKNN 部署 YOLOv5n 320×320 INT8，检测框会在编码前画到输出视频并通过 RTMP 发布到
MediaMTX/VLC。为了让视频不被 NPU 推理拖慢，我把 Video 和 AI 做成异步通路，视频约 10 FPS，
AI 约 5.95 FPS；同时处理了 MPP Frame 生命周期、Overlay 不能污染参考帧、以及 RTSP/RTMP
断线恢复等工程问题。

## 2 分钟项目介绍

项目目标是在 RK3568 上把“网络输入—硬件媒体—NPU 检测—可视化—网络输出”做成可运行、可
验证的多路工程，而不是只跑一个模型 Demo。每路 Pipeline 用 FFmpeg 接收 H.264 RTSP/MP4，
转为 Annex-B 后交给 MPP 解码；RGA 将 NV12 帧缩放并转为 RGB888，RKNN 运行 YOLOv5n，结果
按原视频坐标映射后用于 Overlay，再由 MPP 编码并经 FFmpeg FLV/RTMP 发布。

最大的性能问题是最初视频输出必须等待一次完整 AI 推理，Video FPS 只有约 1.756。后来我让
解码帧同时进入视频队列和容量为 1 的 AI 队列：视频线程只读取最新有效的 detection snapshot，
AI 线程独立更新它。这样默认 320 INT8 的真实板端回归达到 Video 9.985 FPS、AI 5.946 FPS，
`rknn_run` 约 63 ms。AI 队列只保留最新帧，所以检测不会积压到过期画面上。

工程上我用 MPP buffer 引用计数处理跨线程生命周期，Overlay 不直接写 Decoder Frame，而是
拷贝到独立 DMA32 buffer，避免污染 H.264 参考帧。模型侧没有重新训练，而是通过 RKNN
Toolkit2 做 INT8 量化并从 640 降到 320 输入。四路时默认保持独立 RKNN context，因为它的
Aggregate AI FPS 约 20.46，高于单 context Scheduler 的 13.657；后者则可降低 CPU/RSS，
作为已验证的资源优先备选。最后还加了 RTSP/RTMP 自动恢复与配置驱动多路启动，并用 RK3568、
MediaMTX 和 FFmpeg/VLC 做了板端和拉流验证。

## 重点技术问题

### 1. 为什么使用 MPP，而不是仅依赖 FFmpeg 软件解码/编码？

本项目仍使用 FFmpeg 做 Demux、bitstream filter 和 FLV/RTMP I/O；H.264 编解码交给 RK3568
的 Rockchip MPP，以使用板端硬件媒体能力，并且得到可供 RGA 直接访问的 MPP buffer。目标是
搭建 RK3568 的异构视频链路，不是比较软件编解码器本身。

### 2. RGA 在链路中解决什么问题？

MPP 解码输出是 NV12，而模型需要 RGB888 的固定输入。RGA 在硬件侧完成 NV12 resize 和
NV12→RGB888，输入尺寸由 RKNN 模型属性决定。它优先直接读取 MPP DMA32 dma-buf；只有直接
路径不可用时才回退到 DMA32 拷贝路径。

### 3. 为什么 Video 和 AI 要解耦？

若视频路径等待推理完成，Video FPS 会被 AI 单帧耗时锁住。解耦后，视频线程持续 Overlay、
编码、推流，AI 线程独立更新 detection snapshot。实测串行历史基线为 1.756 FPS，而当前默认
视频输出约 10 FPS；检测结果可以比视频帧率更新得慢。

### 4. 为什么 AI Queue 容量设为 1？

实时预览更在意当前画面而不是逐帧离线分析。容量 1 配合 drop-oldest 在 NPU 忙时替换旧 AI
帧，不让结果落后许多帧。它不会提高“完整处理每帧”的数量，但能限制排队延迟，保证 Overlay
使用的是较新的检测快照。

### 5. drop-oldest 的作用和代价是什么？

作用是限制队列大小、内存和延迟，并优先保留新帧。代价是不能保证每个输入帧都被 AI 分析。
在 600 个视频输出帧的诊断中，AI queue push/pop/drop 为 604/361/243；这是低延迟策略的
直接结果，不应把它误解为 NPU 单次推理失败。

### 6. MPP Frame 跨线程如何保证生命周期？

Decoder 取到 MPP Frame 后，`ManagedVideoFrame` 对底层 `MppBuffer` 增加引用。视频队列和
AI 队列各持有一个独立管理对象；移动、丢帧、清空或消费者析构时都会 `mpp_buffer_put`。因此
Decoder 可以释放自己的 Frame handle，而底层 buffer 会在最后一个消费者结束后释放。

### 7. 为什么不能直接在 Decoder Frame 上画框？

H.264 解码输出可能是后续帧的参考帧。直接写入会把检测框带入参考链，造成后续画面历史框
污染或累积。当前 Overlay 对有检测的帧先复制到独立 DMA32 buffer，并在复制品上画框后编码；
Decoder reference Frame 始终只读。

### 8. 为什么从 640 FP16 换成 320 INT8？

没有重新训练，使用已有 YOLOv5n 预训练模型，经 RKNN Toolkit2 转换/量化。固定测试环境下，
640 FP16 的 `rknn_run` 为 443.196 ms、AI FPS 1.765；320 INT8 为 63.234 ms、AI FPS 5.946。
这是当前项目在速度和既有检测回归之间的实测选择，不是泛化精度结论。

### 9. AI 单帧约 74 ms，为什么实际 AI FPS 只有约 6？

74 ms 只计 RGA、RKNN API 与后处理，不包含等待上游帧。诊断显示推理完成到重新进入
`waitPop` 只有 0.009 ms，没有额外主动节流；但解码输出到 AI 队列呈突发和间隙，突发中的旧
帧又被容量 1 的队列替换。因而端到端 AI FPS 同时由处理耗时、输入到达节奏和低延迟丢帧策略
决定，不能简单按 `1/74 ms` 计算。

### 10. 多路为什么最终选择独立 RKNN context？

四路固定测试中，独立 context 的 Aggregate AI FPS=20.460，单 context FIFO Scheduler 为
13.657。Scheduler 将 CPU 从 86% 降至 42%，RSS 从 288,416 KB 降至 193,904 KB，但项目当前
优先吞吐，因此默认独立 context。两种方案的取舍应按产品的吞吐或资源约束决定。

### 11. Shared Scheduler 的工程价值是什么？

它验证了同一个 RKNN context 不应被多个线程并发调用：所有 `rknn_inputs_set`、`rknn_run`、
`rknn_outputs_get` 和后处理由一个 FIFO worker 串行执行。该实验同时验证了多路公平、任务
取消和资源生命周期；即使目前不作为默认，它为资源受限场景提供了可复用的设计依据。

### 12. RTSP 断线为什么需要重建 Decoder？

新的 RTSP H.264 会话不能安全复用旧会话的解码参考状态。恢复时先清空 Video/AI 队列和旧
Detection snapshot，等待在途 Frame 释放，再重新打开输入并 reset MPP Decoder。若新输入的
分辨率与已初始化 Encoder 不一致，当前代码会明确失败，而不是错误复用旧 stride/buffer。

### 13. RTMP 恢复为什么要强制 IDR 和 SPS/PPS？

新连接的播放器需要从可独立解码的关键帧开始。RTMP Sink 重连成功后请求下一帧 IDR，Encoder
配置为每个 IDR 携带 SPS/PPS，让 MediaMTX/VLC 的新会话不必等待旧 GOP 的参数集。

### 14. 如何避免多路 Detection 串流？

每个 `StreamPipeline` 自己拥有 detector、AI queue、detection mutex 和 snapshot。snapshot
同时保存 detections、source PTS、原始宽高；视频线程只读取本 Pipeline 且 PTS/分辨率匹配的
结果。`PipelineManager` 还拒绝重复 stream name 和输出 URL。

### 15. 当前项目还有哪些边界？

目前主要支持 H.264 RTSP/MP4，不处理音频；真实摄像头、小时级稳定性、温升、功耗和 E2E
延迟 P50/P95/P99 尚未完成。项目已做真实板端和短时网络恢复验证，但不应描述为量产 NVR 或
经过长期认证的系统。
