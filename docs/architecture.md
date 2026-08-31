# 系统架构

## 设计目标与范围

该工程面向 RK3568 上的多路 H.264 视频分析：每路完成 RTSP/MP4 输入、MPP 解码、RGA
预处理、RKNN YOLOv5n 推理、检测结果 Overlay、MPP 编码和 RTMP/FLV 输出。设计优先保证：

- 视频输出与 AI 推理解耦，AI 较慢时仍输出接近输入节奏的视频；
- AI 结果优先反映最新画面，不无限积压历史推理任务；
- MPP Frame 与 Detection 不跨路串用；
- RTSP/RTMP 短时断线后可恢复；
- 每路资源和失败边界独立。

默认多路实现为一路一个 `StreamPipeline`、一个 `RKNNDetector`、一个 RKNN context。单
context Shared NPU Scheduler 仅是已验证的历史资源优化探索，不在当前 `main` 的默认架构中。

## 部署关系

```mermaid
flowchart TB
    subgraph Host[Ubuntu 20.04 开发机]
        Build[CMake Release Cross Build]
        Media[MediaMTX<br/>RTSP / RTMP]
        Client[FFmpeg / VLC]
    end

    subgraph Board[Topeet RK3568<br/>Buildroot 2021.11 / Linux 5.10]
        App[ai_stream_demo]
        MPP[Rockchip MPP]
        RGA[Rockchip RGA]
        RKNN[RKNN Runtime / NPU]
        App --> MPP
        App --> RGA
        App --> RKNN
    end

    Build -- SCP / SSH --> App
    Media -- RTSP input --> App
    App -- RTMP output --> Media
    Media --> Client
```

## 单路线程与数据流

`StreamPipeline::run()` 创建解码线程和 AI 推理线程；调用 `run()` 的 Pipeline worker 线程
同时承担视频输出消费。`queueDecodedFrames()` 从 MPP 取到一个 Frame 后构造两个独立的
`ManagedVideoFrame` 引用，分别推入视频队列和 AI 队列。

```mermaid
flowchart LR
    subgraph DecodeThread[Decode thread]
        Input[RTSP / MP4] --> Source[VideoSource<br/>FFmpeg demux + Annex-B]
        Source --> Decoder[VideoDecoder<br/>MPP H.264]
        Decoder --> Frame[ManagedVideoFrame<br/>MPP buffer ref]
    end

    Frame --> VQ[Video Queue<br/>config queue_capacity<br/>drop-oldest]
    Frame --> AQ[AI Queue<br/>capacity=1<br/>drop-oldest]

    subgraph VideoThread[Pipeline worker: Video path]
        VQ --> SnapshotRead[Read latest valid<br/>Detection snapshot]
        SnapshotRead --> Overlay[VideoOverlay<br/>independent DMA32 buffer]
        Overlay --> Encoder[StreamEncoder<br/>MPP H.264]
        Encoder --> Sink[RtmpSink<br/>FFmpeg FLV / RTMP]
    end

    subgraph InferenceThread[Inference thread: AI path]
        AQ --> RGA[RgaProcessor<br/>NV12 resize + RGB888]
        RGA --> Detector[RKNNDetector<br/>RKNN + YOLO decode + NMS]
        Detector --> SnapshotWrite[Write latest<br/>Detection snapshot]
    end

    SnapshotWrite -. mutex-protected .-> SnapshotRead
```

## Camera input and unified frame ownership

MP4/RTSP follows FFmpeg demux and MPP H.264 decode; OV5695 uses `CameraVideoSource` directly.
Both produce `ManagedVideoFrame`, after which Video Queue, AI Queue, RGA, RKNN, Overlay and MPP
Encode are identical. The camera uses V4L2 `VIDEO_CAPTURE_MPLANE`, NV12 and MMAP. A DQBUF frame is
copied row-by-row into an application-owned MPP DMA buffer before QBUF. Driver-owned mmap memory must
not enter asynchronous queues: hardware may overwrite it while Video/AI consumers still read it.

The verified camera configuration is `/dev/video-camera0`, NV12 1280x720@15 FPS.

## Code Reading Order

1. `src/main.cpp` — CLI/config entry points.
2. `src/pipeline_manager.cpp` — independent and Mosaic lifecycle.
3. `src/stream_pipeline.cpp` — shared video/AI orchestration.
4. `src/video_source.cpp`, `src/video_decoder.cpp` — MP4/RTSP input.
5. `src/camera_video_source.cpp` — OV5695 V4L2 NV12 capture.
6. `src/common.cpp` — `ManagedVideoFrame` ownership.
7. `include/bounded_queue.h`, `src/rga_processor.cpp`, `src/rknn_detector.cpp` — AI path.
8. `src/video_overlay.cpp`, `src/stream_encoder.cpp`, `src/rtmp_sink.cpp` — output path.
9. `src/mosaic_compositor.cpp` — latest-snapshot composition.

### Video queue 与 AI queue

- 视频队列容量来自 `PipelineConfig::queue_capacity`，默认值为 3；满时丢最旧帧。
- AI 队列固定容量为 1；同样丢最旧帧。它保存的不是“必须全部分析”的离线任务，而是当前
  最值得推理的帧，因此 AI 过载时不会形成历史检测积压。
- 视频路径不等待 AI 推理完成；每帧读取最近一次可用检测结果并继续编码/推流。
- Detection snapshot 带 source PTS 与源分辨率。只有 snapshot 有效、分辨率一致且 detection
  PTS 不晚于当前视频帧时，Overlay 才使用它，避免把未来或另一格式的结果画到当前 Frame。

实测 320 INT8 的单次 AI Pipeline 约 74 ms，但实时输入的 MPP/RTSP 解码到达节奏存在突发和
间隙。容量为 1 的 AI 队列会丢弃突发中的旧帧，所以端到端 AI FPS 约 6，而视频输出仍约
10 FPS；这是最新帧优先的预期行为，不是将 AI 帧无限堆积以换取统计 FPS。

## Frame 所有权与 MPP 生命周期

MPP Decoder 的输出 Frame 可能是 H.264 后续帧的参考帧，不能跨线程无保护使用，也不能被
Overlay 原地写入。

```mermaid
sequenceDiagram
    participant VD as VideoDecoder
    participant MPP as MPP Buffer
    participant VF as ManagedVideoFrame
    participant VQ as Video Queue
    participant AQ as AI Queue
    participant C as Consumers

    VD->>MPP: decode_get_frame
    VD->>VF: construct twice, mpp_buffer_inc_ref
    VD->>VD: release/deinit MppFrame handle
    VF->>VQ: move push
    VF->>AQ: move push
    alt queue full
        VQ->>MPP: dropped frame destructor → mpp_buffer_put
        AQ->>MPP: dropped frame destructor → mpp_buffer_put
    end
    VQ->>C: move pop / video output
    AQ->>C: move pop / inference
    C->>MPP: ManagedVideoFrame release → mpp_buffer_put
```

关键规则：

1. `ManagedVideoFrame` 构造时增加 `MppBuffer` 引用；移动语义转移唯一释放责任。
2. 队列丢帧、清空、正常消费和对象析构都会释放引用。
3. `VideoDecoder` 在将 Frame 封装完成后即可释放 MPP Frame handle；buffer 因引用计数仍然
   有效。
4. RTSP 重连屏障会先清空两条队列，并等待在途 Frame consumer 结束，再重置 Decoder。

## RGA 与 Overlay

`RgaProcessor` 预处理 MPP 的 NV12 Frame：优先把解码 buffer 的 dma-buf fd 直接交给 RGA；
若该路径不可用，则复制到 DMA32 source buffer 后继续处理。RGA 输出 resize NV12 与 RGB888，
后者由 RKNN 使用。当前 RGA 输入尺寸从 RKNN 模型 tensor 属性取得，因此默认模型为
320×320 时不存在 640 的输入硬编码。

`VideoOverlay` 在存在检测结果时：

1. 分配/复用独立 DMA32 output buffer；
2. 复制当前 NV12 Frame；
3. 以 width、height、horizontal/vertical stride、buffer size 为边界绘制框和文字；
4. 在 dma-buf CPU 同步保护内写入；
5. 将副本交给 `StreamEncoder`。

因此 MPP 解码参考帧保持只读，检测框不会通过 H.264 参考链污染后续画面。

## 多路 Pipeline

```mermaid
flowchart TB
    CLI[Single / --stream CLI] --> Manager[PipelineManager]
    Config[--config path] --> Loader[ConfigLoader<br/>optional fixed schema]
    Loader --> Manager

    Manager --> P0[StreamPipeline camera0<br/>Source / Decoder / Queues / RGA<br/>RKNN Context 0 / Overlay / Encoder / Sink]
    Manager --> P1[StreamPipeline camera1<br/>Source / Decoder / Queues / RGA<br/>RKNN Context 1 / Overlay / Encoder / Sink]
    Manager --> PN[StreamPipeline cameraN<br/>RKNN Context N]
    P0 --> Status[PipelineStatus summary]
    P1 --> Status
    PN --> Status
```

`PipelineManager` 在启动前拒绝空配置、重复 stream name 和重复 output URL。它为每路创建
一个 worker；一路初始化/运行失败会记录在该路 `PipelineStatus` 中，不会主动终止其他 worker。
当前独立 context 模式的实测四路 Aggregate AI 吞吐优于单 context Scheduler 探索，因此前者
作为 `main` 默认。

## 动态 Mosaic 输出

Mosaic 是独立多路输出的互斥配置模式。它不改变每个 `StreamPipeline` 的 Decode、队列、
RGA、RKNN、Detection snapshot 或 Overlay；不同的是每路 Overlay 完成后，向
`MosaicCompositor` 发布一份由该组件拥有的最新 NV12 snapshot。发布动作使用同步 RGA copy，
因此 compositor 从不保留解码 Frame、裸指针或其他 Pipeline 的 buffer。

```mermaid
flowchart LR
    P0[Pipeline 0\nOverlay snapshot] --> MC[MosaicCompositor\nlatest tile / stream]
    P1[Pipeline 1\nOverlay snapshot] --> MC
    PN[Pipeline N\nOverlay snapshot] --> MC
    MC --> RGA[RGA scale + compose\ndynamic grid]
    RGA --> E[one MPP H.264 Encoder]
    E --> S[one RtmpSink]
    S --> M[MediaMTX live/mosaic]
```

布局由 stream 数动态推导：`cols=ceil(sqrt(N))`，`rows=ceil(N/cols)`。每个 tile 在其 cell
中等比例缩放并居中，未占用部分填黑；画布也先统一清为 NV12 黑色。compositor 仅保留每路
最新 snapshot，不创建跨路的 FIFO 堆积。Pipeline 断流、重连前清理或结束时主动 invalidate
对应 snapshot，故 tile 变黑而不会复用旧画面；恢复后的下一份 Overlay snapshot 立即替换。

compositor 自己持有双画布 MPP buffer，并由单一线程按配置 FPS 进行 RGA 合成、MPP 编码和
RTMP 推送。其 RTMP Sink 复用既有的断线重连、IDR 和 SPS/PPS 策略；这确保 Mosaic 模式是
**一条输出流、一个 Encoder、一个 Sink**，而不是 N 路编码后再拼接。

## 配置加载与启动入口

`main` 提供三种互斥入口：

1. 单路位置参数；
2. 重复 `--stream <name> <input> <output>` 的多路 CLI；
3. `--config <path>`。

配置模式由 `ConfigLoader` 读取项目固定 schema 的 `model`、`labels`、`max_frames`、
`queue_capacity` 和 `streams`，将每一项转换为原有 `PipelineConfig` 后交给同一个
`PipelineManager`。它不创建第二套 Pipeline/线程模型，也不支持完整 YAML 语法。`run.sh`
仅切换至脚本所在项目目录并启动默认 `config/config.yaml`；不会启动 MediaMTX 或 FFmpeg。

## 网络恢复与时序

### RTSP 输入恢复

`VideoSource` 对 RTSP 使用 TCP、`stimeout`/`rw_timeout` 10 秒上限和 `AVIOInterruptCB`。读包
失败后：关闭旧输入 → 设置重连屏障 → 清空旧视频/AI队列与 Detection snapshot → 等待在途
Frame 释放 → 每秒重试打开输入 → 重置 MPP Decoder。重连后若分辨率与已经初始化的 Encoder
不一致，明确失败而不是复用旧 stride/buffer。

### RTMP 输出恢复

`RtmpSink` 的打开、header 与写包也受 `AVIOInterruptCB` 和 10 秒超时限制。写入失败不会直接
关闭 Video/AI 线程：Sink 关闭并每秒重试；重连成功时请求下一帧 IDR。Encoder 设置为每个 IDR
携带 SPS/PPS。实时 RTMP 输出以单调时钟毫秒生成 FLV 时间戳，避免实际视频帧率低于编码名义
帧率时播放器长期停在旧帧。

## 模块职责

| 模块 | 职责 | 主要依赖 |
|---|---|---|
| `VideoSource` | H.264 流选择、Demux、Annex-B、RTSP I/O 超时 | FFmpeg |
| `VideoDecoder` | MPP H.264 解码、DMA32 buffer group、重置 | Rockchip MPP |
| `ManagedVideoFrame` | 跨线程 MPP buffer 引用生命周期 | MPP buffer API |
| `BoundedQueue` | 固定容量、阻塞取帧、drop-oldest、统计 | C++11 |
| `RgaProcessor` | NV12/RGB 预处理、直接路径与回退 | Rockchip RGA |
| `RKNNDetector` | 模型加载、推理、YOLO head 解码、NMS | RKNN Runtime |
| `VideoOverlay` | stride-aware NV12 绘制、独立 DMA32 buffer | dma-buf / CPU |
| `StreamEncoder` | MPP H.264 编码、IDR、SPS/PPS | Rockchip MPP |
| `RtmpSink` | FLV/RTMP 封装、时间戳、输出重连 | FFmpeg |
| `StreamPipeline` | 每路线程、快照与资源编排 | C++11 thread |
| `PipelineManager` | 多路启动、隔离和汇总 | C++11 thread |
| `ConfigLoader` | 固定 schema 配置 → `PipelineConfig` | C++11 iostream |
| `MosaicCompositor` | 每路最新 Overlay snapshot、动态布局、RGA 合成、单路编码/推流 | MPP / RGA / FFmpeg |

## 当前边界

- 输入当前限制为 H.264 RTSP/MP4，未处理音频。
- 不支持运行时热更新、动态增删 Pipeline 或输入分辨率变化后的 Encoder 重配置。
- 已完成短时网络恢复验证，但未完成真实摄像头、小时级耐久、温升、功耗和延迟分位数验证。
