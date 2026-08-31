# RK3568 Multi-Stream AI Video Pipeline

运行在真实 RK3568 开发板上的多路实时 AI 视频分析系统。项目以 C++ 实现，使用
FFmpeg、Rockchip MPP、RGA 和 RKNN 完成视频输入、硬件媒体处理、YOLOv5n 检测、结果
可视化与网络发布；不是 PC 模拟链路。

```text
RTSP / MP4 → FFmpeg Demux → MPP H.264 Decode → RGA
           → RKNN YOLOv5n 320×320 INT8 → Detection Overlay
           → MPP H.264 Encode → RTMP → MediaMTX / VLC
```

## 核心特性

- Rockchip MPP H.264 硬件解码与硬件编码。
- RGA 完成 NV12 resize 与 RGB888 推理输入转换，优先直读 MPP DMA32 buffer。
- 默认部署 YOLOv5n 320×320 INT8 RKNN 模型；使用已有预训练模型，不重新训练。
- Video Path 与 AI Path 异步解耦：视频输出不被 AI 推理速率直接阻塞。
- AI Queue 固定容量为 1，并采用 drop-oldest，优先推理最新画面、限制检测延迟。
- MPP Frame 引用计数跨线程管理，避免 Frame 生命周期错误。
- 编码前绘制检测框、类别和置信度；Overlay 使用独立 DMA32 buffer，不修改解码参考帧。
- 支持多个独立 `StreamPipeline` 并发运行、独立输入输出和异常隔离。
- RTSP 输入与 RTMP 输出具备短时断线自动恢复能力。
- 支持固定 schema 配置文件、多路配置与 `./run.sh` 一键启动。
- 支持动态 N 路 Mosaic：每路独立完成 AI/Overlay，RGA 合成为一路画布后只进行一次 MPP
  编码和 RTMP 发布。

## 系统架构

单路 Pipeline 有一个解码生产线程、一个视频输出消费线程和一个 AI 推理线程。解码后的
MPP Frame 以独立引用分别进入视频队列与 AI 队列；AI 的最新 Detection snapshot 只会用于
PTS 不早于检测帧的后续视频帧。

```mermaid
flowchart LR
    Input[RTSP / MP4<br/>H.264] --> Demux[FFmpeg Demux<br/>Annex-B]
    Demux --> Decode[MPP H.264 Decode]
    Decode --> VQ[Video Queue<br/>configurable, drop-oldest]
    Decode --> AQ[AI Queue<br/>capacity=1, drop-oldest]

    AQ --> RGA[RGA<br/>NV12 resize + RGB888]
    RGA --> NPU[RKNN<br/>YOLOv5n 320 INT8]
    NPU --> Snapshot[Latest Detection<br/>Snapshot]

    VQ --> Overlay[Overlay latest valid Detection<br/>separate DMA32 buffer]
    Snapshot --> Overlay
    Overlay --> Encode[MPP H.264 Encode]
    Encode --> RTMP[FFmpeg FLV / RTMP]
    RTMP --> Preview[MediaMTX / VLC]
```

多路默认模式采用一路一 Pipeline、一路一 RKNN context 的吞吐优先设计：

```mermaid
flowchart TB
    Manager[PipelineManager] --> P0[Pipeline 0<br/>RKNN Context 0]
    Manager --> P1[Pipeline 1<br/>RKNN Context 1]
    Manager --> P2[Pipeline 2<br/>RKNN Context 2]
    Manager --> P3[Pipeline 3<br/>RKNN Context 3]
    P0 --> NPU[NPU]
    P1 --> NPU
    P2 --> NPU
    P3 --> NPU
```

曾在独立实验分支验证过单 context Shared NPU Scheduler，但它不是当前默认：在本项目的
四路测试中它节省 CPU/RSS，却降低聚合 AI 吞吐。更详细的线程、所有权和重连流程见
[架构说明](docs/architecture.md)。

## 核心性能结果

以下数据均来自固定 `mediamtx/test.mp4`、真实 RK3568、相同阈值和现有工程日志；它们不
等同于模型精度评测或通用硬件跑分。

### Video / AI 解耦

| 阶段                             | Video Output FPS | 说明                                       |
| -------------------------------- | ---------------: | ------------------------------------------ |
| 串行完整 AI Pipeline（历史基线） |            1.756 | 视频输出被完整 AI 推理阻塞                 |
| 异步 Video / AI Pipeline（当前） |       约 9.95–10 | 视频保持接近 10 FPS 输入节奏，检测独立更新 |

### 模型部署优化

| 模型                             |    AI FPS |    `rknn_run` | AI Pipeline total |
| -------------------------------- | --------: | ------------: | ----------------: |
| YOLOv5n 640×640 FP16             |     1.765 |    443.196 ms |        566.739 ms |
| **YOLOv5n 320×320 INT8（默认）** | **5.946** | **63.234 ms** |     **73.742 ms** |

相对 640 FP16，当前默认模型的实测 AI FPS 约为 3.37 倍，`rknn_run` 降低约 85.7%。

### 四路并发：吞吐优先默认与资源收敛实验

| 指标               | 默认：4 个独立 RKNN context | Shared Scheduler 实验：1 个 context |
| ------------------ | --------------------------: | ----------------------------------: |
| Video FPS / stream |                 9.861–9.895 |                         9.880–9.888 |
| AI FPS / stream    |                 5.058–5.171 |                            约 3.414 |
| Aggregate AI FPS   |                      20.460 |                              13.657 |
| CPU                |                         86% |                                 42% |
| Max RSS            |                  288,416 KB |                          193,904 KB |

因此当前默认保留独立 RKNN context，以优先获得四路 Aggregate AI 吞吐；Shared Scheduler
作为已验证的资源收敛方案保留在历史实验分支。完整数据、测试条件和限制见
[性能报告](docs/performance_report.md)。

## 关键工程设计

### Video / AI 异步解耦

早期单线程中，编码必须等待 RGA、RKNN 和后处理完成，视频 FPS 因而被 AI FPS 限制。
现在解码帧同时进入视频输出队列和容量为 1 的 AI 队列：视频路径持续完成 Overlay、编码和
推流；AI 路径只更新最新检测快照。AI 来不及处理时丢弃旧 AI 帧，而不是累积历史任务。

### MPP Frame 生命周期与 Overlay

`ManagedVideoFrame` 在 Frame 跨线程前增加 `MppBuffer` 引用，队列移动、丢弃和析构均会
释放引用。解码参考帧只读；有检测结果时，Overlay 先复制到独立 DMA32 encoder buffer，再
按 width、height、stride 和 buffer 边界绘制，避免 H.264 参考帧被污染或历史框累计。

### Edge AI 模型部署

项目使用已有 YOLOv5n 预训练模型，经 RKNN Toolkit2 进行 INT8 量化，并把输入从
640×640 调整到 320×320。RGA 输入尺寸读取 RKNN tensor 属性；YOLO detection head 的
grid 由实际输出 tensor 推导，检测框再映射回原视频坐标。640 FP16 和 640 INT8 模型保留作
历史对照。

### 网络自动恢复

RTSP 读包超时/断开后，Pipeline 清空旧 Frame 和 Detection snapshot，等待在途引用释放，
重新打开 FFmpeg 输入并重建 MPP Decoder。RTMP 写入失败后，Sink 低频重连；成功时请求下一
帧 IDR，MPP 在每个 IDR 携带 SPS/PPS，使新 MediaMTX/VLC 会话可恢复解码。网络 I/O 使用
`AVIOInterruptCB`、10 秒超时并忽略 `SIGPIPE`。

## 快速开始

### 1. 交叉编译

必须使用项目已有 RK3568 ARM64 工具链。推荐 Release preset：

```bash
cmake --preset rk3568-release
cmake --build --preset rk3568-release -j4
```

生成物为 `build-release/ai_stream_demo`（aarch64）。环境路径见
[environment.md](docs/environment.md)。

### 2. 部署到 RK3568

```bash
ssh rk3568 'mkdir -p /root/apps/ai_stream_demo/config /root/apps/ai_stream_demo/model'
scp build-release/ai_stream_demo run.sh labels.txt rk3568:/root/apps/ai_stream_demo/
scp config/config.yaml config/config_multi.yaml config/config_mosaic.yaml rk3568:/root/apps/ai_stream_demo/config/
scp config/config_camera.yaml rk3568:/root/apps/ai_stream_demo/config/
scp model/yolov5n_320_int8.rknn rk3568:/root/apps/ai_stream_demo/model/
```

### 3. 完整启动与停止（测试环境）

#### Ubuntu：启动 MediaMTX

```bash
cd /home/jzl/RK3568/workspace/mediamtx
./mediamtx mediamtx.yml
```

#### Ubuntu：发布测试视频

单路：

```bash
cd /home/jzl/RK3568/workspace/mediamtx
ffmpeg -nostdin -hide_banner -loglevel warning \
  -re -stream_loop -1 -i test.mp4 \
  -an -c:v copy \
  -f rtsp -rtsp_transport tcp \
  rtsp://127.0.0.1:8554/live/input
```

四路（Mosaic 测试）：

```bash
cd /home/jzl/RK3568/workspace/mediamtx
for i in 0 1 2 3; do
  ffmpeg -nostdin -hide_banner -loglevel warning \
    -re -stream_loop -1 -i test.mp4 \
    -an -c:v copy \
    -f rtsp -rtsp_transport tcp \
    "rtsp://127.0.0.1:8554/live/input${i}" \
    </dev/null >"input${i}.log" 2>&1 &
done
```

#### RK3568：OV5695 V4L2 摄像头输入

支持 Local MP4、RTSP H.264 和 OV5695 V4L2 三种输入。MP4/RTSP 经 FFmpeg+MPP Decode；
OV5695 的 NV12 帧由 `CameraVideoSource` 直接进入同一 Video/AI Pipeline，不经过外部
Publisher、RTSP 回环或 H.264 解码。已验证节点为 `/dev/video-camera0`，使用 MMAP、
MPLANE、NV12 1280×720@15 的发布配置（设备原始采集能力为 2592×1944@30）：

```bash
cd /root/apps/ai_stream_demo
./run.sh ./config/config_camera.yaml
```

#### RK3568：启动程序

普通模式：

```bash
cd /root/apps/ai_stream_demo
./run.sh
```

Mosaic 模式：

```bash
cd /root/apps/ai_stream_demo
./run.sh ./config/config_mosaic.yaml
```

VLC：

```text
普通模式：rtsp://192.168.50.10:8554/live/demo
Mosaic：  rtsp://192.168.50.10:8554/live/mosaic
```

#### 停止整个系统

RK3568 前台运行时按 `Ctrl+C`，必要时：

```bash
pkill -f ai_stream_demo
```

Ubuntu：

```bash
pkill -f "ffmpeg.*live/input"
pkill -f mediamtx
```

检查是否已停止：

```bash
ps aux | grep '[f]fmpeg.*live/input'
ps aux | grep '[m]ediamtx'
```

### 4. 其他启动方式

配置文件：

```bash
./ai_stream_demo --config ./config/config.yaml
./ai_stream_demo --config ./config/config_multi.yaml
./ai_stream_demo --config ./config/config_mosaic.yaml
```

旧 CLI 仍兼容：

```bash
./ai_stream_demo <input> <output> [model] [labels] [max-frames] [queue-capacity]

./ai_stream_demo \
  --stream camera0 <input0> <output0> \
  --stream camera1 <input1> <output1> \
  --model ./model/yolov5n_320_int8.rknn \
  --labels ./labels.txt --max-frames 0 --queue-capacity 3
```

查看帮助：

```bash
./ai_stream_demo --help
```

## 配置文件

`--config` 与 CLI 参数模式互斥。加载器是无第三方依赖、只面向本项目固定字段的轻量 YAML
子集，并不是通用 YAML parser。相对路径按启动 `ai_stream_demo` 时的工作目录解释；
`run.sh` 已保证从项目根目录启动。

```yaml
model: ./model/yolov5n_320_int8.rknn
labels: ./labels.txt
max_frames: 0
queue_capacity: 3

streams:
  - name: camera0
    input: rtsp://192.168.50.10:8554/live/input0
    output: rtmp://192.168.50.10:1935/live/camera0
  - name: camera1
    input: rtsp://192.168.50.10:8554/live/input1
    output: rtmp://192.168.50.10:1935/live/camera1
```

启动前会检查必填字段、正数队列容量和 stream 格式；重复名称/输出地址由
`PipelineManager` 拒绝。

### Mosaic 配置

Mosaic 与独立多路输出互斥。启用后 stream 只写 `name` 和 `input`；所有流各自完成
Decode、RGA、RKNN 与 Overlay，再由一个 Mosaic compositor 合成为一个输出。它按
`cols = ceil(sqrt(N))`、`rows = ceil(N / cols)` 自动布局；每格保持原始宽高比，剩余区域
填充黑色。示例位于 `config/config_mosaic.yaml`：

```yaml
mosaic:
  enabled: true
  output: rtmp://192.168.50.10:1935/live/mosaic
  width: 1024
  height: 768
  fps: 10
streams:
  - name: camera0
    input: rtsp://192.168.50.10:8554/live/input0
```

`width`、`height` 必须为正偶数，`fps` 必须为正数。任一路暂时失效时其 tile 变为黑色，
其他输入和单一 Mosaic 输出继续运行；恢复后该 tile 更新为最新 Overlay 图像。

## 项目结构

```text
ai_stream_demo/
├── CMakeLists.txt / CMakePresets.json  # ARM64 Release 构建
├── run.sh                              # 默认配置一键启动
├── config/                             # 单路、多路与 Mosaic 示例配置
├── include/                            # 模块接口、队列与公共类型
├── src/                                # FFmpeg / MPP / RGA / RKNN Pipeline 实现
├── model/                              # 320 INT8 默认模型与历史对照模型
├── tools/                              # RKNN 模型转换和校准辅助脚本
├── docs/                               # 架构、性能、开发与环境文档
└── labels.txt                          # COCO 80 类标签
```

## 验证环境

- Topeet RK3568，4 × Cortex-A55，aarch64，约 4 GB RAM。
- Buildroot 2021.11，Linux 5.10。
- Ubuntu 20.04 交叉开发环境；CMake 3.22.1。
- FFmpeg、Rockchip MPP、RGA、RKNN Runtime 1.4.0 / Driver 0.9.6。
- MediaMTX 用于 RTSP 输入与 RTMP/RTSP 预览。
- 默认模型：YOLOv5n 320×320 INT8。

## 当前边界

- 当前输入主要面向 H.264 的 RTSP/MP4，不处理音频。
- RTSP 已用 MediaMTX 循环测试源与短时断线恢复验证，尚未完成真实摄像头和长期量产环境验证。
- 未完成小时级稳定性、温升、功耗与端到端延迟分位数认证。
- 本项目定位为面向真实 RK3568 平台的多路 AI 视频工程项目，不是量产 NVR 产品。

## 文档

- [技术架构](docs/architecture.md)
- [性能报告与历史 Benchmark](docs/performance_report.md)
- [开发记录](docs/development_log.md)
- [环境配置](docs/environment.md)
- [MVP 开发路线](docs/mvp_development_plan.md)
- [协作约束](AGENTS.md)
