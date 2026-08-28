# 系统架构

## 架构目标

当前架构围绕 RK3568 单机多路 AI 视频 MVP 设计：每路视频拥有独立的视频资源和故障边界；
多路模式通过一个共享 RKNN context 的 FIFO NPU Scheduler 使用 NPU，并通过有界队列防止
处理速度落后时延迟无限增长。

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

    Manager --> Scheduler[SharedNpuScheduler<br/>one RKNNDetector / one context]
    Manager --> P1[StreamPipeline A]
    Manager --> P2[StreamPipeline B]
    Manager --> PN[StreamPipeline N]

    subgraph Isolation[每路独立资源与故障边界]
        P1 --> R1[Source + Decoder + Queue + RGA + Snapshot + Encoder + Sink]
        P2 --> R2[Source + Decoder + Queue + RGA + Snapshot + Encoder + Sink]
        PN --> RN[Source + Decoder + Queue + RGA + Snapshot + Encoder + Sink]
    end

    R1 --> Scheduler
    R2 --> Scheduler
    RN --> Scheduler

    P1 --> Summary[PipelineStatus Summary]
    P2 --> Summary
    PN --> Summary
```

`PipelineManager` 在多路启动前只加载一次模型并启动 `SharedNpuScheduler` worker。每个
`StreamPipeline` 为自己的 RGA RGB buffer 提交一次同步任务；该 buffer 在任务完成前不被
再次写入，Scheduler 是唯一调用 `rknn_inputs_set`、`rknn_run`、`rknn_outputs_get` 和
YOLO 后处理的线程。每路在 Scheduler 中最多有一个在途任务，调度器按 FIFO 取任务；因此
快速流不能积累历史推理任务，原有容量 1、drop-oldest 的 AI 队列继续优先保留较新帧。

每个 `StreamPipeline` 内部仍启动一个解码线程，因此每路至少包含一个管理/处理线程和一个
解码生产线程。一路初始化或运行失败不会中断其他 Pipeline；一个结束的流只停止其自身的
提交，Manager 在所有 Pipeline 结束后关闭 Scheduler、唤醒尚未执行的任务并汇总指标。

## 模块依赖

| 模块 | 上游 | 下游 | 主要外部依赖 |
|---|---|---|---|
| `VideoSource` | MP4/RTSP | `VideoDecoder` | FFmpeg avformat、avcodec |
| `VideoDecoder` | Annex-B packet | `ManagedVideoFrame` | Rockchip MPP |
| `ManagedVideoFrame` | MPP Frame | `BoundedQueue` | MPP buffer API |
| `BoundedQueue` | 解码线程 | 处理线程 | C++11 mutex、condition variable |
| `RgaProcessor` | NV12 Frame | `SharedNpuScheduler` / `RKNNDetector` | Rockchip RGA、dma-heap |
| `RKNNDetector` | RGB888 | Detection | RKNN Runtime |
| `SharedNpuScheduler` | 每路 RGB888 task | 每路 Detection | C++11 thread、RKNN Runtime |
| `VideoOverlay` | Detection + 只读 NV12 Frame | 独立的已绘制 NV12 Frame | CPU、DMA32、dma-buf sync |
| `StreamEncoder` | 已绘制 NV12 Frame | `RtmpSink` | Rockchip MPP |
| `RtmpSink` | H.264 packet | FLV/RTMP | FFmpeg avformat、avcodec |
| `StreamPipeline` | `PipelineConfig` | `PipelineStatus` | pthread / C++ thread |
| `PipelineManager` | 多路配置 | 状态汇总 | C++ thread |

## 关键设计选择

### 一路一视频 Pipeline、共享多路 NPU

视频资源仍按路隔离，便于异常隔离。多路模式将 RKNN 模型、context 和实际 NPU 调用收敛到
一个 Scheduler，避免多份模型和多个线程并发操作同一 context；代价是全部推理按 FIFO
串行，Aggregate AI FPS 受单 context 的实际吞吐上限约束。单路位置参数模式不经过
Scheduler，保持原有独立 `RKNNDetector` 兼容性。

### 固定容量、丢最旧帧

实时分析更关注新画面而不是完整处理历史帧。`drop-oldest` 能限制队列深度；对于不按真实时间节拍读取的本地 MP4，小容量队列会产生大量丢帧，这是预期行为。离线完整处理应增大队列或增加输入节拍控制。

### DMA32 与 Reduced-Copy

当前 RK3568 环境下，MPP 解码 buffer 优先从 DMA32 buffer group 分配，使 RGA 能直接读取其 dma-buf fd。若直接路径不可用，`RgaProcessor` 将 NV12 复制到 `/dev/dma_heap/system-dma32` buffer 后继续处理，保证功能可用。

## 当前架构边界

- 共享 Scheduler 仅实现 FIFO 公平性，尚未实现动态优先级或按流限速。
- 没有音频 Demux、编码或复用链路。
- 已有编码前画面 Overlay，但没有独立的检测结果元数据输出协议。
- 没有断流重连、动态增删 Pipeline 或运行时配置热更新。
- 没有阶段延迟和 E2E 延迟的内置埋点。
- `config/config.yaml` 尚未接入，当前配置来自命令行。
