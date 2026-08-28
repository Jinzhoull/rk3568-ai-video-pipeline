# 系统架构

## 架构目标

当前架构围绕 RK3568 单机多路 AI 视频 MVP 设计：每路视频拥有独立资源和故障边界，通过 MPP、RGA 和 RKNN 使用芯片硬件能力，并通过有界队列防止处理速度落后时延迟无限增长。

## 部署架构

```mermaid
flowchart TB
    subgraph Host[Ubuntu 20.04 开发机]
        SourceTree[C++11 源码]
        Toolchain[RK3568 ARM64 Toolchain]
        Sysroot[FFmpeg ARM64 Sysroot]
        Build[CMake Cross Build]
        Server[MediaMTX<br/>RTSP / RTMP]
        Receiver[FFmpeg / VLC<br/>RTMP Client]
        SourceTree --> Build
        Toolchain --> Build
        Sysroot --> Build
    end

    subgraph Board[Topeet RK3568 / Buildroot / Linux 5.10]
        App[ai_stream_demo]
        MPP[Rockchip MPP]
        RGA[Rockchip RGA]
        NPU[RKNN Runtime / NPU]
        App --> MPP
        App --> RGA
        App --> NPU
    end

    Build -- SCP / SSH --> App
    App -- RTMP --> Server --> Receiver
```

## 单路数据流

```mermaid
flowchart LR
    subgraph DecodeThread[解码生产线程]
        Input[MP4 / RTSP<br/>H.264]
        Demux[VideoSource<br/>FFmpeg Demux]
        BSF[h264_mp4toannexb]
        Decode[VideoDecoder<br/>MPP Decode]
        Retain[ManagedVideoFrame<br/>MPP inc_ref]
        Input --> Demux --> BSF --> Decode --> Retain
    end

    Queue[BoundedQueue<br/>固定容量 / drop-oldest]

    subgraph ProcessThread[AI 与输出消费线程]
        RgaResize[RgaProcessor<br/>NV12 resize]
        RgaRgb[RGA<br/>NV12 to RGB888]
        Infer[RKNNDetector<br/>YOLOv5n]
        Post[NMS]
        Overlay[VideoOverlay<br/>Box / Label / Confidence]
        Encode[StreamEncoder<br/>MPP H.264 Encode]
        Mux[RtmpSink<br/>FFmpeg FLV Mux]
        Output[FLV File / RTMP]

        RgaResize --> RgaRgb --> Infer --> Post --> Overlay --> Encode
        Encode --> Mux --> Output
    end

    Retain --> Queue
    Queue --> RgaResize
    Queue --> Overlay
```

RGA 预处理只读受引用计数保护的 MPP 解码 Frame。RGA 优先通过 dma-buf fd 读取解码 buffer；RKNN 使用 RGA 生成的 RGB888 buffer。`RKNNDetector` 解码 80×80、40×40、20×20 三层原始 YOLOv5 检测头并执行 NMS。存在检测结果时，`VideoOverlay` 先将当前 NV12 内容复制到独立 DMA32 buffer，再按 width、height、horizontal stride、vertical stride 和 buffer size 做边界保护并绘制检测框、类别和置信度，最后将副本交给 `StreamEncoder`。解码器参考帧始终只读，避免 Overlay 通过 H.264 帧间参考传播和累计。

## Frame 生命周期与 Backpressure

```mermaid
sequenceDiagram
    participant VS as VideoSource
    participant VD as VideoDecoder
    participant MF as ManagedVideoFrame
    participant Q as BoundedQueue
    participant SP as Process Thread
    participant MPP as MPP Buffer

    VS->>VD: Annex-B packet
    VD->>MPP: 输出 NV12 buffer
    VD->>MF: 构造 VideoFrame
    MF->>MPP: mpp_buffer_inc_ref
    VD->>VD: mpp_frame_deinit
    MF->>Q: move push
    alt 队列已满
        Q->>Q: pop oldest
        Q->>MPP: oldest mpp_buffer_put
    end
    Q->>SP: move pop
    SP->>SP: RGA / RKNN / copy-on-overlay / Encode / Sink
    SP->>MPP: ManagedVideoFrame 析构并 put
```

所有权规则：

- `VideoDecoder` 创建并短暂持有 `MppFrame`。
- `ManagedVideoFrame` 在解码帧离开 Decoder 前增加 `MppBuffer` 引用计数。
- Frame 通过移动语义进入和离开 `BoundedQueue`，不复制 buffer 内容。
- 队列丢帧、正常消费和 Pipeline 析构最终都会调用 `mpp_buffer_put`。
- 队列满时丢弃最旧帧，让系统优先处理较新的画面，限制排队延迟和内存占用。
- MPP 输入返回 `MPP_ERR_BUFFER_FULL` 时，解码线程先提取可用帧再重试当前 packet，将硬件输入拥塞纳入 Backpressure 流程。

## 多路并发架构

```mermaid
flowchart TB
    CLI[main / CLI] --> Manager[PipelineManager]
    Config[main --config] --> Loader[ConfigLoader\nfixed schema]
    Loader --> Manager

    Manager --> P1[StreamPipeline A]
    Manager --> P2[StreamPipeline B]
    Manager --> PN[StreamPipeline N]

    subgraph Isolation[每路独立资源与故障边界]
        P1 --> R1[Source + Decoder + Queue + RGA + RKNN + Encoder + Sink]
        P2 --> R2[Source + Decoder + Queue + RGA + RKNN + Encoder + Sink]
        PN --> RN[Source + Decoder + Queue + RGA + RKNN + Encoder + Sink]
    end

    P1 --> Summary[PipelineStatus Summary]
    P2 --> Summary
    PN --> Summary
```

`PipelineManager` 为每个配置启动一个工作线程。每个 `StreamPipeline` 内部再启动一个解码线程，因此当前每路至少包含一个管理/处理线程和一个解码生产线程。一路初始化或运行失败不会中断其他 Pipeline；所有线程结束后，Manager 汇总每路成功状态和运行指标。

`main` 只在入口处选择 CLI 或 `--config <path>` 两种互斥模式。配置模式由轻量
`ConfigLoader` 读取 `model`、`labels`、`max_frames`、`queue_capacity` 和 `streams`，把每个
stream 转换为原有 `PipelineConfig` 后交给同一个 `PipelineManager`。它不创建第二套
Pipeline 管理、线程或资源生命周期逻辑；该加载器只支持项目示例中的固定 YAML 子集。

## 模块依赖

| 模块 | 上游 | 下游 | 主要外部依赖 |
|---|---|---|---|
| `VideoSource` | MP4/RTSP | `VideoDecoder` | FFmpeg avformat、avcodec |
| `VideoDecoder` | Annex-B packet | `ManagedVideoFrame` | Rockchip MPP |
| `ManagedVideoFrame` | MPP Frame | `BoundedQueue` | MPP buffer API |
| `BoundedQueue` | 解码线程 | 处理线程 | C++11 mutex、condition variable |
| `RgaProcessor` | NV12 Frame | `RKNNDetector` | Rockchip RGA、dma-heap |
| `RKNNDetector` | RGB888 | Detection | RKNN Runtime |
| `VideoOverlay` | Detection + 只读 NV12 Frame | 独立的已绘制 NV12 Frame | CPU、DMA32、dma-buf sync |
| `StreamEncoder` | 已绘制 NV12 Frame | `RtmpSink` | Rockchip MPP |
| `RtmpSink` | H.264 packet | FLV/RTMP | FFmpeg avformat、avcodec |
| `StreamPipeline` | `PipelineConfig` | `PipelineStatus` | pthread / C++ thread |
| `PipelineManager` | 多路配置 | 状态汇总 | C++ thread |
| `ConfigLoader` | 固定 schema 配置文件 | `PipelineConfig` 列表 | C++11 iostream |

## 关键设计选择

### 一路一 Pipeline

该设计直接复用已验证的单路链路，资源边界清晰，便于异常隔离。代价是每路独立加载 RKNN context，随着路数增长会增加内存占用并竞争共享硬件资源。

### 固定容量、丢最旧帧

实时分析更关注新画面而不是完整处理历史帧。`drop-oldest` 能限制队列深度；对于不按真实时间节拍读取的本地 MP4，小容量队列会产生大量丢帧，这是预期行为。离线完整处理应增大队列或增加输入节拍控制。

### DMA32 与 Reduced-Copy

当前 RK3568 环境下，MPP 解码 buffer 优先从 DMA32 buffer group 分配，使 RGA 能直接读取其 dma-buf fd。若直接路径不可用，`RgaProcessor` 将 NV12 复制到 `/dev/dma_heap/system-dma32` buffer 后继续处理，保证功能可用。

### 网络恢复边界

RTSP 读包失败只会让当前 `StreamPipeline` 进入重连状态，不关闭整个 Pipeline。重连屏障先
暂停旧帧消费、清空 Video/AI 队列和 Detection snapshot，并等待已经取出的 MPP buffer
引用释放；随后关闭旧 FFmpeg 会话、重新打开 RTSP 并重建 `VideoDecoder`，从新的 H.264
会话开始解码。输入尺寸与初始化后的 Encoder 不一致时明确报错，不将旧 stride/buffer
用于新格式。

RTMP 失败与视频处理解耦：`RtmpSink` 失联后 Video/AI 继续消费有界队列，Sink 以低频
重建。成功重连后 `StreamEncoder` 请求下一帧 IDR；`MPP_ENC_HEADER_MODE_EACH_IDR`
使 SPS/PPS 随 IDR 输出。FFmpeg 网络 I/O 通过 `AVIOInterruptCB` 和 10 秒协议超时限制，
同时忽略 `SIGPIPE`，使断开的 TCP 写入作为可恢复错误返回。

## 当前架构边界

- 没有共享 NPU 调度器，多路推理依赖各 Pipeline 独立 RKNN context。
- 没有音频 Demux、编码或复用链路。
- 已有编码前画面 Overlay，但没有独立的检测结果元数据输出协议。
- 没有动态增删 Pipeline 或运行时配置热更新；RTSP/RTMP 短时断线自动恢复已实现。
- 没有阶段延迟和 E2E 延迟的内置埋点。
- 配置加载不依赖第三方 YAML 库，仅支持本项目固定 schema；不支持完整 YAML 语法。
