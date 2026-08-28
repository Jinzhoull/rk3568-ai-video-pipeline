# AGENTS.md

## 项目名称

基于 RK3568 的多路音视频实时 AI 分析与低延迟推流系统。

工程名与可执行文件名：`ai_stream_demo`。

## 项目目标

构建一个运行于 RK3568 边缘设备上的多路音视频 AI 分析系统，体现 Linux C++、多线程并发、音视频处理、异构计算和实时性能优化能力。

最终链路：

`RTSP / MP4 -> FFmpeg Demux -> MPP Decode -> RGA Resize / Format Convert -> RKNN NPU Inference -> Result Fusion / Overlay -> MPP Encode -> RTMP Push`

## 当前开发阶段

- S0 环境与基线已完成。
- `docs/mvp_development_plan.md` 的阶段 1 单路链路、阶段 2 模块化封装、阶段 3 多路并发和阶段 4 性能优化均已完成，并通过真实 RK3568 验收。
- 当前已跑通 `MP4 / RTSP -> FFmpeg -> MPP Decode -> RGA -> RKNN -> Detection Overlay -> MPP Encode -> RTMP`；RTSP 网络输入已用 MediaMTX 循环测试源验证，真实摄像头仍需单独接入验证。
- 当前处于阶段 5 最终展示：README、架构说明和真实性能基线报告已生成；长期稳定性和阶段延迟分位数仍待专项验证。
- 当前链路：`MP4 / RTSP -> FFmpeg -> MPP Decode -> RGA -> RKNN -> Detection Overlay -> MPP Encode -> RTMP`。
- 当前任务依次为 FFmpeg 输入、MPP 解码、RGA 预处理、RKNN 推理、MPP 编码和 RTMP 推流。
- 原 `docs/development_plan.md` 保留为最终目标规划；当前实施顺序和阶段验收以 `docs/mvp_development_plan.md` 为准。

## 当前开发模式

MVP 优先开发。

执行规则：

- 优先复用已有测试代码。
- 不提前进行复杂架构设计。
- 不提前实现多路。
- 每完成一个模块必须在 RK3568 上验证。
- 当前模块通过 RK3568 验证后再进入下一阶段。
- 先跑通单路完整链路，再进行工程化封装。

MVP 开发路线：

1. 阶段 1：单路完整链路已跑通，并已在 RK3568 实际运行验收。
2. 阶段 2：主要模块已在阶段 1 中按最新开发要求完成封装；后续继续在当前模块边界上整理。
3. 阶段 3：多个视频 Pipeline、Pipeline Manager、多路调度和异常隔离已完成。
4. 阶段 4：Frame 管理、减少 copy、BoundedQueue 和 Backpressure 性能优化已完成。
5. 阶段 5：README、架构说明和性能基线已完成；继续补齐长期稳定性、阶段延迟分位数和最终展示数据。

当前工程实际状态：

- `VideoSource` 已封装 MP4/RTSP 打开、H.264 视频流选择、连续读包和 `h264_mp4toannexb` 转换。
- `VideoDecoder` 已封装 MPP H.264 连续解码、`info_change`、EOS、帧获取和安全释放；解码输出优先使用 DMA32 buffer group，`MPP_ERR_BUFFER_FULL` 按可恢复背压处理。
- `ManagedVideoFrame` 使用 MPP buffer 引用计数明确跨线程 Frame 所有权，移动语义负责安全转移和释放。
- `BoundedQueue` 已实现固定容量、阻塞取帧、关闭唤醒、丢最旧帧策略及 pushed、popped、dropped、maximum depth 统计。
- `StreamPipeline` 已拆分解码生产线程和预处理、推理、编码、输出消费线程，队列容量默认为 3，可通过单路位置参数或多路 `--queue-capacity` 配置。
- `RgaProcessor` 已封装 dma32 缓冲、NV12 resize 和 RGB888 转换；优先将 MPP DMA32 解码 buffer fd 直接交给 RGA，板端不支持时自动回退至已验证的 dma32 拷贝路径。
- `RKNNDetector` 已完成实际 RKNN 输入、NPU 运行、三个 YOLOv5 原始检测头的 anchor/grid 解码、数值校验和 NMS；不再直接误读额外的 25200×85 输出。
- `VideoOverlay` 已完成检测框、类别和置信度的 NV12 绘制，包含坐标裁剪、stride、buffer size 和 dma-buf CPU 同步保护；存在检测时使用独立 DMA32 encoder buffer，禁止原地修改 MPP 解码参考帧。
- `StreamEncoder` 已完成 MPP H.264 硬编码、码率/帧率/GOP 配置和 SPS/PPS 获取。
- `RtmpSink` 已完成 FFmpeg FLV 封装、文件输出和 RTMP 推流。
- `StreamPipeline` 已串联完整单路链路；`src/main.cpp` 只负责命令行参数和启动。
- `PipelineManager` 已实现一路一线程的多路并发调度、状态汇总和异常隔离；多路模式使用
  `SharedNpuScheduler` 只加载一个 `RKNNDetector` / RKNN context，并由 FIFO worker 串行执行
  RKNN API 与 YOLO 后处理，每路仍独立保留视频资源、RGA、Detection snapshot、Overlay、编码和输出。
- 命令行同时支持原单路模式和重复 `--stream <name> <input> <output>` 的多路模式。
- `labels.txt` 已复用工程内 `model_convert/yolov5/data/coco.yaml` 的 80 类名称。
- RK3568 文件输出回归通过：30 帧处理成功，生成的 FLV 在板端完整解码返回 0。
- RK3568 真实 RTMP 验收通过：推送至 Ubuntu `192.168.50.10:1935`，接收文件包含 100 帧 H.264、640×360、30 fps，完整解码无错误。
- RK3568 Detection Overlay 文件输出验收通过：输出画面中实际可见位置正确的检测框、类别名称和置信度。
- MediaMTX v1.20.1 的 `live/demo` 发布通过；Ubuntu 从 `rtmp://192.168.50.10:1935/live/demo` 实际拉流、保存和完整解码通过。
- RK3568 双路文件并发验收通过：两路各处理 20 帧，两个 FLV 均可完整解码。
- RK3568 异常隔离验收通过：一路输入不存在时，另一路仍独立处理 10 帧并生成可解码 FLV；管理器正确汇总为 1/2 成功。
- RK3568 双路 RTMP 并发验收通过：两路各推送 30 帧至 Ubuntu `192.168.50.10:1935` 和 `192.168.50.10:1936`，两个接收文件均为 H.264、640×360、30 fps，完整解码无错误。
- RK3568 阶段 4 单路背压验收通过：容量 2 时解码 367 帧、处理 5 帧、丢弃 362 帧，最大队列深度为 2，Pipeline 正常结束且输出可完整解码。
- RK3568 阶段 4 双路文件回归通过：容量 20 时两路各解码 367 帧、处理 20 帧、丢弃 345 帧，最大队列深度均为 20，两个 FLV 均可完整解码。
- RK3568 阶段 4 Reduced-Copy 验收通过：双路各 20 个处理帧全部由 RGA 直接读取 MPP DMA32 buffer，每路 `rga_direct=20`、`rga_copied=0`。
- RK3568 阶段 4 双路 RTMP 回归通过：两路各推送 20 帧至 Ubuntu `192.168.50.10:1937` 和 `192.168.50.10:1938`；接收文件均为 H.264、640×360、30 fps、20 帧，完整解码无错误。
- RK3568 阶段 5 单路基准通过：完整处理 100 帧耗时 56.943 秒，吞吐 1.756 fps，CPU 时间占比 48.9%，最大 RSS 65,168 KB，无队列丢帧，RGA 直通 100 帧，输出完整解码无错误。
- RK3568 阶段 5 双路基准通过：两路各处理 50 帧耗时 41.803 秒，聚合吞吐 2.392 fps，每路等效吞吐 1.196 fps，CPU 时间占比 71.0%，最大 RSS 103,576 KB；两路均无队列丢帧且 RGA 全部直通，输出完整解码无错误。
- `README.md`、`docs/architecture.md` 和 `docs/performance_report.md` 已生成，性能报告只记录真实实测数据并明确未采集项。
- `CMakeLists.txt` 当前链接 FFmpeg、RGA、MPP、RKNN Runtime 和 `pthread`。
- 默认模型为 `model/yolov5n_320_int8.rknn`；`model/yolov5n.rknn`（640 FP16）和
  `model/yolov5n_640_int8.rknn`（640 INT8）保留为历史 Benchmark 对照，`labels.txt` 已存在。
- `build/ai_stream_demo` 已存在，并且是 ARM aarch64 可执行文件。

MVP 可复用代码：

- `../mpp_test/main.cpp`：可复用 MPP H.264 解码初始化、buffer group、送包、取帧、`info_change` 处理、NV12 输出和资源释放流程。
- `../rga_test/main.cpp`：可复用 dma-heap 分配与映射、NV12 resize、NV12 转 RGB、结果输出和资源释放流程。
- `../rknn_test/main.cpp`：可复用模型加载、`rknn_init`、版本查询、输入设置、`rknn_run`、输出获取、输出释放和 context 销毁流程。
- `src/video_decoder.cpp` 与 `include/video_decoder.h`：复用现有 `VideoDecoder` 解码封装作为 MVP 的 MPP 解码起点。
- `src/rknn_detector.cpp` 与 `include/rknn_detector.h`：复用现有 RKNN 模型加载和 context 生命周期代码，补齐真实推理。
- `model/yolov5n_320_int8.rknn` 与 `labels.txt`：当前默认复用的 YOLOv5n INT8 模型和标签；
  两个 640 模型继续保留作历史 Benchmark 对照。
- `../common/mpp/`、`../common/rga/` 和 `../common/toolchain.cmake`：继续复用已验证的 ARM64 库、头文件和交叉编译配置。

## RK3568 硬件环境

- 开发板：Topeet RK3568
- SoC：Rockchip RK3568
- CPU：4 x Cortex-A55
- 架构：aarch64
- 内存：4 GB，实际约 3.8 GiB
- 目标系统：Buildroot 2021.11
- 内核：Linux 5.10
- 目标板地址：`192.168.50.20`
- 目标板用户：`root`

已验证能力：

- MPP：`librockchip_mpp.so`，H.264 硬解码验证成功。
- RGA：`librga.so`，NV12 转换验证成功。
- RKNN：`librknnrt.so`，模型加载和 NPU 运行验证成功。

## Ubuntu 开发环境

- 操作系统：Ubuntu 20.04
- 虚拟机：VMware
- Ubuntu 地址：`192.168.50.10`
- 工作区：`~/RK3568/workspace`
- CMake：3.22.1

## SDK 路径

- SDK：`~/RK3568/SDK/rk3568_linux_5.10`
- RKNN 头文件：`/home/jzl/RK3568/SDK/rk3568_linux_5.10/external/rknpu2/runtime/RK356X/Linux/librknn_api/include`
- RKNN aarch64 库：`/home/jzl/RK3568/SDK/rk3568_linux_5.10/external/rknpu2/runtime/RK356X/Linux/librknn_api/aarch64`
- 公共工具链文件：`../common/toolchain.cmake`
- MPP 头文件与库：`../common/mpp/inc`、`../common/mpp`
- RGA 文件：`../common/rga`
- FFmpeg ARM64 头文件与库：`~/RK3568/sysroot/usr/include`、`~/RK3568/sysroot/usr/lib`

## 交叉编译方式

RK3568 工程必须使用交叉编译，因为工程依赖 ARM64 架构库。

- 文档记录的工具链：`aarch64-none-linux-gnu-gcc`，版本 10.3.1。
- `../common/toolchain.cmake` 实际配置 C 编译器为 `aarch64-rockchip1031-linux-gnu-gcc`，C++ 编译器为 `aarch64-rockchip1031-linux-gnu-g++`。
- sysroot：`/home/jzl/RK3568/SDK/rk3568_linux_5.10/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/aarch64-none-linux-gnu/libc`。

## 编译命令

在 `ai_stream_demo/build` 目录执行文档规定的 CMake 配置命令：

```bash
cmake .. -DCMAKE_TOOLCHAIN_FILE=../../common/toolchain.cmake
```

当前 `build/Makefile`、`build/CMakeCache.txt` 和 `build/ai_stream_demo` 已存在；缓存中的源码目录为 `ai_stream_demo`，工具链文件为 `../../common/toolchain.cmake`。

## 部署方式

按环境文档复制可执行文件：

```bash
scp ai_stream_demo rk3568:/root/apps/ai_stream_demo/
```

在目标板运行：

```bash
ssh rk3568
cd /root/apps/ai_stream_demo
./ai_stream_demo
```

## SSH 方式

```bash
ssh rk3568
```

SSH 别名 `rk3568` 对应目标板 `192.168.50.20`，用户为 `root`。

## 代码规范

以下约定来自当前 CMake 和源码：

- 使用 C++11；`CMakeLists.txt` 设置了 `CMAKE_CXX_STANDARD 11`。
- 头文件使用 include guard。
- 类型名使用 PascalCase，例如 `VideoDecoder`、`VideoFrame`、`RKNNDetector`。
- 成员函数使用 lowerCamelCase，例如 `getFrame`、`releaseFrame`、`loadModel`。
- RKNN 类私有成员使用尾下划线，例如 `ctx_`、`initialized_`；修改该类时保持一致。
- 初始化、解码、取帧、模型加载和推理接口使用 `bool` 表示成功或失败。
- MPP 帧、MPP 上下文、缓冲组和 RKNN 上下文由对应类析构或释放函数清理。
- 继续使用 `include/` 存放头文件、`src/` 存放实现、`config/` 存放配置、`model/` 存放 RKNN 模型。

## 开发流程

- 先能跑，再工程化。
- 优先从 `mpp_test`、`rga_test`、`rknn_test` 和 `ai_stream_demo` 现有实现中复用已验证代码。
- 当前按 FFmpeg 输入、MPP 解码、RGA 预处理、RKNN 推理、MPP 编码、RTMP 推流的顺序逐个打通。
- 每完成一个模块，使用规定的 ARM64 工具链编译、部署到 RK3568，并在 RK3568 实际运行验证。
- 当前模块未通过 RK3568 验证，不进入下一模块。
- 单路完整链路通过后，才进行阶段 2 工程化封装。
- 工程化完成后才进入多路并发；多路完成后才进入 Frame 管理、减少 copy、BoundedQueue 和 Backpressure 优化。
- 最后进行性能测试、稳定性测试、README 和最终数据整理。
- `docs/development_plan.md` 中的多路、指标、容错、性能定位和长期稳定性要求继续作为最终目标，不作为当前 MVP 阶段的提前实现内容。

## 禁止事项

- 禁止在 RK3568 工程中直接执行不带工具链参数的 `cmake ..`。
- 禁止跳过阶段验收进入下一阶段。
- 禁止在测量之前开展性能优化。
- 禁止在单路 MVP 跑通前进行复杂架构设计。
- 禁止在工程化封装完成前提前实现多路。
- 禁止以新方案替换现有 FFmpeg、MPP、RGA、RKNN 技术路线。
