# RK3568 AI Video Pipeline

基于 RK3568 的多路 AI 视频分析与 RTMP 推流 MVP。项目使用 FFmpeg、Rockchip MPP、RGA 和 RKNN，在真实 RK3568 开发板上完成 H.264 输入、硬件解码、图像预处理、YOLOv5n 推理、检测结果 Overlay、硬件编码和 FLV/RTMP 输出。

## 项目状态

核心 MVP 已完成并通过真实 RK3568 验证：

- 单路完整 AI 视频链路已跑通。
- 输入、解码、预处理、推理、编码和输出已模块化。
- 支持多个独立 Pipeline 并发运行和故障隔离。
- 已实现 MPP Frame 引用计数、有界队列、丢帧背压和队列监控。
- RGA 可直接读取 MPP DMA32 解码 buffer，失败时自动回退至 dma32 拷贝路径。
- YOLO 检测框、类别名称和置信度会绘制到 stride-aware NV12 Frame，并在 MPP 编码前完成 Overlay。
- MP4 文件、FLV 文件输出和双路 RTMP 推流均已通过板端验收。
- MediaMTX `live/demo` 实时发布、Ubuntu RTMP 拉流和 H.264 完整解码已实测通过。
- RTSP 输入和 RTMP 输出均支持断线自动恢复；恢复后自动请求 IDR，避免新会话等待旧 GOP。

当前仍有明确边界：RTSP 网络输入已用 MediaMTX 和现有测试视频验收，但尚未接入真实摄像头；未处理音频；长期稳定性和阶段延迟分位数仍待专项测试。因此，本项目当前属于“功能完整的多路 AI 视频 MVP”，不是最终量产版本。

## 处理链路

```mermaid
flowchart LR
    Input[MP4 / RTSP<br/>H.264] --> Source[FFmpeg<br/>VideoSource]
    Source --> Decoder[MPP H.264<br/>VideoDecoder]
    Decoder --> Queue[BoundedQueue<br/>drop-oldest]
    Queue --> RGA[RGA<br/>NV12 resize + RGB888]
    RGA --> RKNN[RKNN NPU<br/>YOLOv5n + NMS]
    RKNN --> Overlay[VideoOverlay<br/>box + label + confidence]
    Queue --> Overlay
    Overlay --> Encoder[MPP H.264<br/>StreamEncoder]
    Encoder --> Sink[FFmpeg FLV<br/>file / RTMP]
```

解码与后续处理运行在不同线程。完整架构、Frame 所有权和多路调度关系见 [架构说明](docs/architecture.md)。

## 技术栈

- C++11、CMake、pthread
- FFmpeg：Demux、H.264 Annex-B 转换、FLV 封装和 RTMP I/O
- Rockchip MPP：H.264 硬件解码和编码
- Rockchip RGA：NV12 resize、NV12 转 RGB888
- RKNN Runtime：YOLOv5n NPU 推理
- RK3568：4 × Cortex-A55、约 3.8 GiB 内存、Linux 5.10、Buildroot 2021.11

项目继续使用现有 FFmpeg、MPP、RGA 和 RKNN 方案，没有替换硬件媒体链路。

## 当前推荐模型

默认运行模型为 `model/yolov5n_320_int8.rknn`（YOLOv5n 320×320 INT8）。命令行
显式传入 `[model]` 或 `--model <path>` 时仍可选择 `yolov5n.rknn`（640 FP16）或
`yolov5n_640_int8.rknn`（640 INT8）作历史 Benchmark 对照。

标准循环 RTSP 输入 `mediamtx/test.mp4` 的真实 RK3568 实测结果为：Video Output FPS
约 9.95、AI FPS 约 5.98、`rknn_run` 平均约 63.3 ms、AI Pipeline total 平均约
73.8 ms。该标准视频的模型回归对象为 **person** 和 **car**；此前日志中的 bird
抽样结果不再作为该视频的模型精度判断依据。

## 工程结构

```text
ai_stream_demo/
├── CMakeLists.txt
├── AGENTS.md
├── run.sh                   # 使用默认配置的一键启动脚本
├── README.md
├── config/
│   ├── config.yaml          # 默认单路配置
│   └── config_multi.yaml    # 双路配置示例
├── docs/
│   ├── architecture.md
│   ├── performance_report.md
│   ├── development_plan.md
│   ├── environment.md
│   └── mvp_development_plan.md
├── include/                 # 模块接口与公共数据结构
├── model/
│   ├── yolov5n_320_int8.rknn  # 默认推荐模型
│   ├── yolov5n_640_int8.rknn  # 历史 Benchmark 对照
│   └── yolov5n.rknn           # 历史 FP16 Benchmark 对照
├── src/                     # 模块实现与程序入口
└── labels.txt               # COCO 80 类标签
```

## 模块说明

| 模块 | 主要职责 |
|---|---|
| `VideoSource` | 打开 MP4/RTSP，选择 H.264 视频流，通过 bitstream filter 输出 Annex-B 数据 |
| `VideoDecoder` | MPP H.264 解码、DMA32 buffer group、`info_change`、EOS、输入背压和 RTSP 重连后的安全重建 |
| `ManagedVideoFrame` | 通过 MPP buffer 引用计数管理 Frame 跨线程生命周期 |
| `BoundedQueue` | 固定容量队列、阻塞取帧、关闭通知、drop-oldest 和队列统计 |
| `RgaProcessor` | NV12 resize、RGB888 转换、MPP buffer 直通和拷贝回退 |
| `RKNNDetector` | RKNN 模型加载、NPU 推理、YOLOv5 三层原始检测头解码和 NMS |
| `VideoOverlay` | 将当前 NV12 帧复制到独立 DMA32 buffer 后绘制检测框、类别和置信度，避免污染 MPP 解码参考帧 |
| `StreamEncoder` | MPP H.264 编码、码率/帧率/GOP、SPS/PPS 和下一帧 IDR 请求 |
| `RtmpSink` | FLV 封装、文件写入、RTMP 推流和受超时保护的网络 I/O |
| `StreamPipeline` | 单路资源组合、解码生产线程和 AI/编码消费线程 |
| `PipelineManager` | 多路启动、独立线程、异常隔离和运行状态汇总 |
| `ConfigLoader` | 读取固定 schema 的配置文件，并转换为既有 `PipelineConfig` |

## 开发环境

- Ubuntu 20.04，CMake 3.22.1
- SDK：`~/RK3568/SDK/rk3568_linux_5.10`
- 工具链文件：`../common/toolchain.cmake`
- FFmpeg ARM64 sysroot：`~/RK3568/sysroot`
- 开发板 SSH：`ssh rk3568`
- 开发板部署目录：`/root/apps/ai_stream_demo`

更完整的路径和板端信息见 [环境文档](docs/environment.md)。

## 交叉编译

必须使用项目现有 ARM64 工具链，不能直接执行不带工具链参数的 `cmake ..`。

```bash
cd ai_stream_demo
mkdir -p build
cd build
cmake .. -DCMAKE_TOOLCHAIN_FILE=../../common/toolchain.cmake
cmake --build . -j4
```

生成文件为 `build/ai_stream_demo`，目标架构应为 ARM aarch64。

## 部署

```bash
ssh rk3568 "mkdir -p /root/apps/ai_stream_demo/model"
scp build/ai_stream_demo labels.txt rk3568:/root/apps/ai_stream_demo/
scp model/yolov5n_320_int8.rknn rk3568:/root/apps/ai_stream_demo/model/
```

进入板端目录：

```bash
ssh rk3568
cd /root/apps/ai_stream_demo
```

部署配置启动功能时还需要同步部署可执行文件、`run.sh` 和 `config/` 目录：

```bash
scp build/ai_stream_demo run.sh rk3568:/root/apps/ai_stream_demo/
scp config/config.yaml config/config_multi.yaml rk3568:/root/apps/ai_stream_demo/config/
```

## 运行方式

### 配置文件与一键启动（推荐）

默认配置为单路 RTSP 输入和 RTMP 输出。在 RK3568 的项目目录执行：

```bash
./run.sh
```

该脚本会切换到自身所在的项目根目录，并执行：

```bash
./ai_stream_demo --config ./config/config.yaml
```

也可以直接指定单路默认配置或双路示例配置：

```bash
./ai_stream_demo --config ./config/config.yaml
./ai_stream_demo --config ./config/config_multi.yaml
```

配置文件只支持当前工程所需的固定字段，不是完整 YAML 实现：

```yaml
model: ./model/yolov5n_320_int8.rknn
labels: ./labels.txt
max_frames: 0
queue_capacity: 3

streams:
  - name: camera0
    input: rtsp://192.168.50.10:8554/live/input
    output: rtmp://192.168.50.10:1935/live/demo
```

`streams` 可包含多路条目；每项必须依次包含 `name`、`input` 和 `output`。顶层字段仅支持
`model`、`labels`、`max_frames`、`queue_capacity` 和 `streams`，并须在 `streams` 前指定。
配置模式与 CLI 模式互斥，不能混用 `--config`、`--stream`、`--model` 等参数。程序会在启动
Pipeline 前检查空字段、队列容量和配置语法；重复 stream 名称或输出 URL 则继续由既有
`PipelineManager` 拒绝。配置中的相对路径按启动 `ai_stream_demo` 时的当前工作目录解释；
`run.sh` 因此适合直接从任意目录调用。

可通过以下命令查看三种运行方式：

```bash
./ai_stream_demo --help
```

### 单路

```bash
./ai_stream_demo \
  <input> <output> \
  [model] [labels] [max-frames] [queue-capacity]
```

文件输出示例：

```bash
./ai_stream_demo \
  ./test.mp4 ./output.flv \
  ./model/yolov5n_320_int8.rknn ./labels.txt 100 3
```

RTMP 输出示例：

```bash
./ai_stream_demo \
  ./test.mp4 rtmp://192.168.50.10:1935/live/demo \
  ./model/yolov5n_320_int8.rknn ./labels.txt 100 3
```

`max-frames=0` 表示处理到输入结束。`queue-capacity` 必须大于 0，默认值为 3。

### MediaMTX 实时预览

Ubuntu 端使用 MediaMTX v1.20.1，配置文件位于工作区 `mediamtx/mediamtx.yml`：

```bash
cd /home/jzl/RK3568/workspace/mediamtx
./mediamtx mediamtx.yml
```

为了让短测试视频持续提供输入，可由 Ubuntu 循环发布到 RTSP 输入路径：

```bash
ffmpeg -hide_banner -loglevel warning \
  -re -stream_loop -1 -i test.mp4 -an -c:v copy \
  -f rtsp -rtsp_transport tcp rtsp://127.0.0.1:8554/live/input
```

RK3568 最终运行命令：

```bash
cd /root/apps/ai_stream_demo
./ai_stream_demo \
  rtsp://192.168.50.10:8554/live/input \
  rtmp://192.168.50.10:1935/live/demo \
  ./model/yolov5n_320_int8.rknn ./labels.txt 0 3
```

VLC 和 Ubuntu 拉流地址均为：

```text
rtmp://192.168.50.10:1935/live/demo
```

### 网络断线自动恢复

仅 `rtsp://` 输入启用自动重连；本地 MP4 的 EOF 仍按正常结束处理。RTSP 读包、打开与
流信息读取使用 FFmpeg `AVIOInterruptCB`、`stimeout` 和 `rw_timeout` 的 10 秒 I/O
上限；断线后每秒尝试一次重连。重连时清空两条有界队列和旧检测快照，等待在途 Frame
释放后重建 MPP Decoder，避免跨 H.264 会话保留参考帧状态。

RTMP 打开、写包和 header 写入同样使用 10 秒 I/O 上限。写入失败不会终止 Video/AI
线程，而是关闭旧 Sink、每秒重试；连接成功后请求 MPP Encoder 下一帧 IDR。Encoder 已
配置为每个 IDR 带 SPS/PPS，因此新的 MediaMTX/VLC 会话可直接解码。结束汇总会打印
RTSP/RTMP 重连尝试和成功次数。

### 多路

```bash
./ai_stream_demo \
  --stream camera-a ./a.mp4 ./a.flv \
  --stream camera-b ./b.mp4 ./b.flv \
  --model ./model/yolov5n_320_int8.rknn \
  --labels ./labels.txt \
  --max-frames 100 \
  --queue-capacity 3
```

每个 `--stream` 需要唯一的名称和输出地址。模型、标签、最大处理帧数和队列容量当前由所有 Pipeline 共享配置值，但每路拥有独立的解码器、RGA、RKNN、编码器和队列实例。

## 运行统计

Pipeline 结束时会输出：

```text
decoded=121 processed=100 dropped=0 max_queue_depth=23 rga_direct=100 rga_copied=0
```

- `decoded`：从 MPP 取得并进入 Frame 管理流程的帧数。
- `processed`：完成 RGA、RKNN、MPP 编码和 Sink 输出的帧数。
- `dropped`：BoundedQueue 因容量限制丢弃的最旧帧数。
- `max_queue_depth`：运行期间观察到的最大队列深度。
- `rga_direct`：RGA 直接读取 MPP DMA32 buffer 的帧数。
- `rga_copied`：使用 dma32 拷贝回退路径的帧数。
- `overlay_frames`：实际绘制过检测结果的输出帧数。
- `overlay_detections`：实际绘制的检测结果总数。

## 已测性能摘要

以下为阶段五的历史 640×640 FP16 基准。当前推荐配置的实时标准输入为
`mediamtx/test.mp4`（768×576、10 fps），RKNN 输入为 320×320 INT8；其最新实测数据见
[性能报告](docs/performance_report.md)。

| 场景 | 处理帧 | 墙钟时间 | 聚合吞吐 | 最大 RSS | 丢帧 | RGA 源图拷贝 |
|---|---:|---:|---:|---:|---:|---:|
| 单路基准 | 100 | 56.943 s | 1.756 fps | 65,168 KB | 0 | 0 |
| 双路并发 | 2 × 50 | 41.803 s | 2.392 fps | 103,576 KB | 0 | 0 |

以上吞吐是完整 AI 处理和编码输出的离线实测吞吐，不等于输出码流中声明的 30 fps。详细测试命令、Backpressure 数据、限制和结论见 [性能报告](docs/performance_report.md)。

## 验证输出

板端可使用 FFmpeg 检查生成文件：

```bash
ffmpeg -v error -i ./output.flv -f null -
```

命令返回 0 且无错误输出，表示文件可以完整解码。阶段四和阶段五的单路、双路文件及双路 RTMP 接收文件均已通过该检查。

## 已知限制

- 仅接受 H.264 视频输入。
- RTSP 网络输入已用 MediaMTX 循环测试源验收，但尚未使用真实 RTSP 摄像头验收。
- 当前不处理音频。
- 多路 Pipeline 各自加载一个 RKNN context，尚未实现统一 NPU 调度器。
- 当前没有 Decode、RGA、RKNN、Encode 和 E2E 延迟的 P50/P95/P99 埋点。
- 已完成 MediaMTX/循环 RTSP 输入的短时断线恢复验证；尚未完成小时级或更长时间的稳定性、温升和功耗测试。
- 配置加载仅面向本项目固定 schema，不支持 YAML 锚点、复杂嵌套或通用 YAML 语法。

## 文档

- [系统架构](docs/architecture.md)
- [性能报告](docs/performance_report.md)
- [MVP 开发路线](docs/mvp_development_plan.md)
- [最终目标规划](docs/development_plan.md)
- [环境配置](docs/environment.md)
- [协作与工程约束](AGENTS.md)
