# RK3568 AI 视频项目性能报告

## Current Recommended Baseline

当前推荐运行配置为 `model/yolov5n_320_int8.rknn`：YOLOv5n 320×320 INT8、视频队列
容量 3、AI 队列容量 1 / drop-oldest，固定输入为
`/home/jzl/RK3568/workspace/mediamtx/test.mp4` 的循环 RTSP。以下是真实 RK3568 的默认
模型收尾回归，不是估算值：

| 指标 | 当前实测 |
|---|---:|
| Video Output FPS | 9.985 |
| AI FPS | 5.946 |
| `rknn_run` | 63.234 ms |
| AI Pipeline total | 73.742 ms |
| RGA 输入 | 320×320 RGB888 |
| Max RSS | 122,272 KB |

输入视频为 768×576、10 fps；person/car、坐标映射、Overlay、MPP 编码、RTMP 发布和
Ubuntu 端 RTSP 拉取解码均已回归通过。当前 AI FPS 低于 `1 / 73.742 ms` 的理论值，是输入
解码到达的突发/间隙与最新帧优先丢帧策略共同造成：600 个视频输出帧中，357 个进入实际
AI 推理，旧 AI 帧不会被历史积压。

### 当前四路默认与历史 Shared Scheduler 探索

当前 `main` 的多路默认是每路独立 RKNN context。在固定 320 INT8、每路 180 视频输出帧
的四路实测中：Video 为 9.861–9.895 FPS / stream，AI 为 5.058–5.171 FPS / stream，
Aggregate AI FPS=20.460，CPU=86%，Max RSS=288,416 KB。

历史分支 `perf/shared-npu-scheduler` 验证过一个 RKNN context 的 FIFO Scheduler：Video
为 9.880–9.888 FPS / stream，Aggregate AI FPS=13.657，CPU=42%，Max RSS=193,904 KB。
它降低 CPU/RSS，但降低本测试的 Aggregate AI 吞吐，因此没有作为当前默认模式合入 `main`。
该数据是架构探索记录，不代表当前代码提供 Shared Scheduler。

## 报告范围

本报告记录 2026-08-25 在真实 Topeet RK3568 开发板上的阶段四验收数据和阶段五基准数据。所有结论均来自当前工程实际运行结果；未采集的数据明确标注，不使用估算值替代实测值。

2026-08-26 增加了 Detection Overlay、RTSP 循环测试输入与 MediaMTX 实时预览。下述阶段四、
阶段五吞吐数据采集于这些功能加入之前，因此继续作为历史 MVP 性能基线，不将其冒充为
Overlay、Video/AI 异步或 320 INT8 后的新性能结果。RTMP 实时输出的时间戳策略随后已改为
单调时钟毫秒，当前推荐基线以本报告顶部数据为准。

## 2026-08-26 功能闭环回归

- RK3568 完成 RKNN 检测，并在 MPP Encode 前将检测框、类别和置信度绘制到 NV12 Frame。
- 板端文件输出中的 Overlay 已实际查看，位置、标签和置信度可见；输出 H.264 可完整解码。
- MediaMTX v1.20.1 已在 Ubuntu 的 `:1935` 提供 `live/demo`，RK3568 发布成功。
- Ubuntu 已从 `rtmp://192.168.50.10:1935/live/demo` 实际抓取 H.264 640×360、30 fps 样本并完整解码，无解码错误。
- 当时的输出验证表明 FLV/RTMP 可被完整解码；后续实时播放器问题修复后，RTMP 输出已改为
  单调时钟毫秒时间戳，当前行为以代码和本报告顶部的推荐基线为准。

当前报告定位为 MVP 性能基线，用于回答以下问题：

- 单路完整 AI 视频处理的实际吞吐和内存占用是多少。
- 两路并发能否正确完成，以及聚合吞吐和资源占用如何变化。
- BoundedQueue 能否限制队列深度并在过载时执行预期丢帧策略。
- RGA 是否真正命中 MPP DMA32 buffer 直通路径。
- 文件和 RTMP 输出是否仍可完整解码。

## 测试环境

| 项目 | 配置 |
|---|---|
| 开发板 | Topeet RK3568 |
| SoC | Rockchip RK3568，4 × Cortex-A55 |
| 内存 | 3,997,076 KB（`/proc/meminfo`） |
| 系统 | Buildroot 2021.11 |
| 内核 | Linux 5.10.160 aarch64 |
| 输入视频 | H.264 High、YUV420P、640×360、30 fps |
| 输入时长 | 12.23 秒 |
| 输入大小 | 732,798 bytes |
| 模型 | YOLOv5n RKNN，输入 640×640×3 |
| RGA Runtime 日志 | 1.9.2 |
| 单路与双路基准后 SoC 温度读数 | 50,000 m°C（50.0 °C，`soc-thermal`） |
| 可执行文件 SHA-256 | `bcd9105bb83bfc67d0806caccd65aa1d5f64e0e8d8e0955f930aeda01ccf8d70` |

开发机与板端可执行文件的 SHA-256 已比对一致。

## 测试方法

应用使用自身日志记录：

- MPP 解码帧数。
- 完整处理并输出帧数。
- 有界队列丢帧数和最大深度。
- RGA 直通帧数和拷贝回退帧数。
- 每路成功或失败状态。

外部采集方式：

- 使用板端 `date +%s%N` 记录程序启动到退出的墙钟时间。
- 每 100 ms 读取 `/proc/<pid>/status`，记录采样到的最大 `VmRSS`。
- 每 100 ms 读取 `/proc/<pid>/stat` 的 `utime + stime`，按 `/proc/stat`、uptime 和 4 个在线 CPU 核推导出的约 100 Hz 时钟换算进程 CPU 时间。
- `CPU % = 进程 CPU 时间 / 墙钟时间 × 100%`。该数值以单个逻辑 CPU 的 100% 为基准，并非整机四核利用率。
- 使用板端或 Ubuntu FFmpeg 将输出完整解码到 null muxer，返回码 0 视为输出完整性通过。

吞吐按完成全部 RGA、RKNN、MPP Encode 和 Sink 写入的帧数除以墙钟时间计算。输出码流标记为 30 fps，但该元数据不代表程序在墙钟时间内具备 30 fps AI 处理能力。

## 基准一：单路完整处理

运行命令：

```bash
./ai_stream_demo \
  ./test.mp4 ./stage5_single_100.flv \
  ./yolov5n.rknn ./labels.txt 100 100
```

结果：

| 指标 | 实测值 |
|---|---:|
| 退出状态 | 0 |
| 墙钟时间 | 56.943 s |
| 完整处理帧数 | 100 |
| 聚合吞吐 | 1.756 fps |
| 平均处理间隔（吞吐换算） | 569.43 ms/frame |
| 进程 CPU 时间 | 27.850 s |
| CPU 时间占比 | 48.9% |
| 最大 RSS | 65,168 KB（约 63.64 MiB） |
| MPP 已取得帧数 | 121 |
| 队列丢帧 | 0 |
| 最大队列深度 | 23 / 100 |
| RGA 直通 | 100 |
| RGA 拷贝回退 | 0 |
| 输出完整解码 | 通过，FFmpeg 返回 0 |

`max-frames=100` 到达后 Pipeline 主动停止，因此 `decoded` 大于 `processed` 不表示丢帧统计错误；停止时队列中仍可能存在已经解码但不再需要处理的 Frame。

## 基准二：双路并发

运行命令：

```bash
./ai_stream_demo \
  --stream stage5-a ./test.mp4 ./stage5_dual_a_50.flv \
  --stream stage5-b ./test.mp4 ./stage5_dual_b_50.flv \
  --model ./yolov5n.rknn \
  --labels ./labels.txt \
  --max-frames 50 \
  --queue-capacity 100
```

结果：

| 指标 | 实测值 |
|---|---:|
| 退出状态 | 0 |
| 墙钟时间 | 41.803 s |
| 完整处理帧数 | 2 × 50 |
| 聚合吞吐 | 2.392 fps |
| 每路等效吞吐 | 1.196 fps |
| 聚合平均处理间隔 | 418.03 ms/frame |
| 进程 CPU 时间 | 29.670 s |
| CPU 时间占比 | 71.0% |
| 最大 RSS | 103,576 KB（约 101.15 MiB） |
| 每路 MPP 已取得帧数 | 72 |
| 每路队列丢帧 | 0 |
| 每路最大队列深度 | 23 / 100 |
| 每路 RGA 直通 | 50 |
| 每路 RGA 拷贝回退 | 0 |
| 两个输出完整解码 | 均通过，FFmpeg 返回 0 |

与单路对比：

- 聚合吞吐由 1.756 fps 提升到 2.392 fps，提升约 36.2%，没有达到线性两倍扩展。
- 每路等效吞吐由 1.756 fps 降至 1.196 fps，下降约 31.9%。
- 最大 RSS 从 65,168 KB 增加到 103,576 KB，增加约 58.9%。
- CPU 时间占比从 48.9% 增加到 71.0%，增加 22.1 个百分点。

这些数据证明双路可以并发工作，同时表明多个 Pipeline 会竞争共享计算或内存资源。当前没有阶段级埋点，不能仅凭该结果把扩展效率下降归因于 NPU、RGA、MPP 或 CPU 中的某一个组件。

## Backpressure 压力结果

阶段四使用不按真实时间节拍读取的本地 MP4，刻意让解码生产速度超过 AI 消费速度。

| 场景 | 容量 | 解码 | 处理 | 丢弃 | 丢帧率 | 最大深度 | 结果 |
|---|---:|---:|---:|---:|---:|---:|---|
| 单路极小队列 | 2 | 367 | 5 | 362 | 98.64% | 2 | Pipeline 成功，输出可解码 |
| 双路文件，每路 | 20 | 367 | 20 | 345 | 94.01% | 20 | 2/2 成功，输出均可解码 |
| 双路 RTMP，每路 | 20 | 367 | 20 | 345 | 94.01% | 20 | 2/2 成功，接收均可解码 |

丢帧率按 `dropped / decoded` 计算。双路容量 20 的每路在到达 `max-frames=20` 时仍有 2 个 Frame 留在队列，因此 `decoded` 不等于 `processed + dropped`。

结论：

- 最大队列深度从未超过配置容量。
- 队列满时 drop-oldest 生效，Pipeline 保持运行，没有出现内存无界增长。
- 本地文件生产速度远高于当前 AI 处理速度，小队列产生高丢帧率符合设计预期。
- 对实时输入，默认容量 3 优先限制排队延迟；对要求完整处理的离线文件，应使用较大容量或增加输入节拍控制。

## Reduced-Copy 验证

测试视频解码 stride 为 640×368，单帧 NV12 源图大小为：

```text
640 × 368 × 3 / 2 = 353,280 bytes
```

单路 100 帧基准中：

- `rga_direct=100`
- `rga_copied=0`
- 避免的应用层源图 `memcpy` 数据量为 35,328,000 bytes，约 33.69 MiB。

双路各 50 帧基准的合计处理帧数同样为 100，因此避免的数据量同样约为 33.69 MiB。该数字表示根据 Frame 大小计算出的未执行拷贝量，不代表实测内存带宽提升。

RGA 仍会生成 640×640 NV12 resize buffer 和 RGB888 推理输入 buffer；Reduced-Copy 只消除了“MPP 解码 NV12 → dma32 source buffer”的逐帧 CPU `memcpy`，不是整个链路完全零拷贝。

## 输出正确性与短时稳定性

已完成的真实板端验证包括：

- 单路文件输出 30 帧和 100 帧回归。
- 单路真实 RTMP 输出 100 帧回归。
- 双路文件各 20 帧和各 50 帧回归。
- 双路真实 RTMP 各 20 帧和各 30 帧回归。
- 一路输入不存在时，另一路独立完成 10 帧的异常隔离回归。
- 阶段五单路 100 帧与双路总计 100 帧测试均以状态 0 退出，输出完整解码无错误。

这些结果证明了功能回归和短时并发稳定性，但不能替代小时级或天级耐久测试。当前没有足够数据声称项目已通过长期稳定性验收。

## 尚未采集的指标

以下指标需要在源码中加入单调时钟埋点或增加专用采集环境，当前报告不提供推测值：

| 指标 | 当前状态 | 建议方法 |
|---|---|---|
| Decode latency P50/P95/P99 | 未采集 | packet 入 MPP 到对应 Frame 出队的 PTS 关联埋点 |
| Queue wait P50/P95/P99 | 未采集 | Frame 入队、出队时间戳 |
| RGA latency P50/P95/P99 | 已采集平均值、最小值、最大值；未采集分位数 | 保持当前 `steady_clock` 分段统计，后续增加固定容量采样或直方图 |
| RKNN latency P50/P95/P99 | 已采集 API 分段平均值、最小值、最大值；未采集分位数 | 保持当前 `steady_clock` 分段统计，后续增加固定容量采样或直方图 |
| Encode latency P50/P95/P99 | 未采集 | MPP encode put/get 前后埋点 |
| E2E latency P50/P95/P99 | 未采集 | 输入 packet 到 Sink write 的跨线程时间戳 |
| NPU 利用率 | 未采集 | 使用板端可用 RKNN/NPU 监控接口 |
| 功耗 | 未采集 | 外部功耗计或板级电源监控 |
| 长时间温升 | 未采集 | 固定环境下持续记录 thermal zone |
| RTSP 抖动和重连 | 未验证 | 接入真实 RTSP 源并注入断流/恢复 |

墙钟吞吐不能替代单帧延迟分位数，二者在流水线和并发系统中含义不同。

## 性能结论

1. 当前完整 AI 链路在 RK3568 上可靠运行，但 640×640 YOLOv5n 的单路离线实测吞吐为 1.756 fps，不能宣称达到 30 fps AI 实时处理。
2. 双路聚合吞吐达到 2.392 fps，证明并发有效，但扩展效率低于线性；需要阶段级延迟数据才能定位共享瓶颈。
3. BoundedQueue 和 drop-oldest 能严格限制队列深度，是当前处理吞吐低于输入 30 fps 时维持低排队延迟的必要机制。
4. MPP DMA32 → RGA 直通在所有阶段五处理帧中命中，源 NV12 的应用层逐帧拷贝已消除。
5. 当前最大 RSS 为单路约 63.64 MiB、双路约 101.15 MiB；多路独立 RKNN context 是后续容量测试需要关注的扩展成本之一。
6. 项目已具备可展示的 MVP 性能基线；进入更深优化前，应先补齐阶段延迟埋点、真实 RTSP 测试和小时级稳定性数据。

## 可复现性说明

复测时需要固定以下条件：

- 使用报告中的同一输入视频、模型和标签文件。
- 使用同一 ARM64 可执行文件或记录新的 SHA-256。
- 记录队列容量和 `max-frames`，否则文件输入的丢帧结果不可比较。
- 测试前记录系统负载、温度和可用内存。
- 性能运行期间不要同时执行 FFmpeg 软件解码；输出完整性检查应在程序退出后进行。
- 至少重复三次并报告中位数后，才能将数据作为稳定的对外 Benchmark；本报告当前记录的是一次可复现基线运行。

## 2026-08-27 AI Pipeline 分解与第一轮低风险优化

本节使用异步 Video/AI 架构后的标准实时环境，输入固定为
`/home/jzl/RK3568/workspace/mediamtx/test.mp4`。Ubuntu 使用 MediaMTX
将该文件以循环 RTSP 发布为 `live/input`；RK3568 从
`rtsp://192.168.50.10:8554/live/input` 读取，以
`rtmp://192.168.50.10:1935/live/demo` 发布。实测输入为 H.264
768×576、10 fps。所有样本均使用同一 `yolov5n.rknn`、`labels.txt`、
640×640 模型输入、confidence=0.25、NMS=0.45、视频队列容量 3、AI
队列容量 1、`max-frames=600`。

性能统计在 AI 线程中使用 `std::chrono::steady_clock`，只在 Pipeline
结束后汇总 count、average、minimum、maximum，不逐帧打印。检测详情仅在
第 1 次和每 30 次推理时打印，避免日志 I/O 干扰基准。

### RKNN Runtime 与张量

| 项目 | 实测值 |
|---|---|
| RKNN Runtime | 1.4.0 (a10f100eb@2022-09-09T09:07:14) |
| RKNN Driver | 0.9.6 |
| 输入 tensor | index 0，1×640×640×3，FP16，NHWC，AFFINE，scale=1，zp=0 |
| output 0 | 1×25200×85×1，2,142,000 elements，FP16，NCHW，AFFINE，scale=1，zp=0 |
| output 1 | 1×3×80×80×85，1,632,000 elements，FP16，UNDEFINED，AFFINE，scale=1，zp=0 |
| output 2 | 1×3×40×40×85，408,000 elements，FP16，UNDEFINED，AFFINE，scale=1，zp=0 |
| output 3 | 1×3×20×20×85，102,000 elements，FP16，UNDEFINED，AFFINE，scale=1，zp=0 |

模型公开 tensor 属性确认是 FP16/AFFINE，不是 INT8。当前调用仍使用
`want_float=1` 和 `is_prealloc=0`；因此 `rknn_outputs_get` 会请求 Runtime
提供 float 输出，并由 Runtime 管理输出 buffer。

SDK 实际提供 `RKNN_QUERY_PERF_RUN` 和 `RKNN_QUERY_PERF_DETAIL`。本轮在
每次 `rknn_outputs_get` 后成功记录前者；它的平均值与应用侧 `rknn_run`
计时一致。`RKNN_QUERY_PERF_DETAIL` 需要在 `rknn_init` 时设置
`RKNN_FLAG_COLLECT_PERF_MASK`，而当前 SDK 头文件明确说明该标志会降低帧率，
故没有把它加入代表性吞吐基准。

### 默认构建基线

基线构建的 `CMAKE_BUILD_TYPE` 为空；实际 C++ flags 是
`-Wall -Wextra -std=gnu++11`，没有 `-O` 优化。600 个视频输出帧期间完成
107 次 AI 推理：

| AI 阶段 | count | average (ms) | min (ms) | max (ms) |
|---|---:|---:|---:|---:|
| RGA resize | 107 | 1.439 | 1.356 | 1.674 |
| RGA NV12→RGB | 107 | 0.978 | 0.900 | 1.144 |
| RGA preprocess total | 107 | 2.427 | 2.317 | 3.323 |
| `rknn_inputs_set` | 107 | 61.958 | 61.431 | 63.084 |
| `rknn_run` | 107 | 440.847 | 431.891 | 446.306 |
| `rknn_outputs_get` | 107 | 49.916 | 47.339 | 51.049 |
| RKNN inference API total（inputs_set 至 outputs_get） | 107 | 552.736 | 540.782 | 559.002 |
| YOLO decode / candidate generation | 107 | 7.121 | 6.190 | 8.016 |
| YOLO sort + NMS | 107 | 0.337 | 0.174 | 0.555 |
| YOLO postprocess total | 107 | 7.460 | 6.367 | 8.384 |
| RKNN Runtime reported NPU run | 107 | 440.840 | 431.884 | 446.283 |
| AI Pipeline total | 107 | 566.979 | 555.315 | 572.213 |

基线 Video Output FPS=9.946，AI Inference FPS=1.764，CPU=54%，最大
RSS=268,912 KB。视频队列仅丢弃 1 帧；AI 队列按设计丢弃 495 帧，最大深度
为 1，优先给 NPU 提供较新的画面。AI 推理共产生 1,033 个检测，抽样中持续
出现 person、car、truck、bird 等正确类别。

### 保留的优化：规范 Release 构建

新增 `CMakePresets.json` 的 `rk3568-release` preset，固定使用现有
`../common/toolchain.cmake`、`CMAKE_BUILD_TYPE=Release`、`-Wall -Wextra`。
实际编译 flags 为 `-Wall -Wextra -O3 -DNDEBUG -std=gnu++11`，未使用
`-ffast-math` 或特定 Cortex-A55 架构参数。

| 指标 | 默认构建 | Release | 变化 |
|---|---:|---:|---:|
| Video Output FPS | 9.946 | 9.949 | +0.03% |
| AI Inference FPS | 1.764 | 1.772 | +0.45% |
| AI Pipeline total | 566.979 ms | 564.289 ms | -0.47% |
| YOLO postprocess total | 7.460 ms | 4.220 ms | -43.4% |
| CPU | 54% | 54% | 无变化 |
| 最大 RSS | 268,912 KB | 268,608 KB | -304 KB |

Release 实测完成 107 次 AI 推理，RGA preprocess=2.436 ms，
`rknn_inputs_set`=61.868 ms，`rknn_run`=441.631 ms，
`rknn_outputs_get`=49.730 ms，RKNN API total=553.234 ms，decode/candidate
=4.137 ms，sort+NMS=0.082 ms。抽样检测与基线同样持续产生 person、car、
truck、bird，AI 检测总数为 1,103；由于异步队列选择的是实时新帧，两个运行的
检测总数不能逐帧一一对应，但未出现类别、坐标或数量异常。

该优化独立提交为 `build: add reproducible RK3568 release preset`。

### 已回退实验：按 index 获取三个 YOLO detection head

后处理只使用 outputs 1、2、3；output 0（25200×85）未被读取。为评估
`want_float=1` 造成的额外转换/分配，本轮实测向 `rknn_outputs_get` 请求 3 个
`rknn_output`，并将它们的 index 设为 1、2、3。当前 RKNN Runtime 1.4.0
没有按这些 index 返回子集：第一个返回 buffer 仍对应 output 0（2,142,000
elements），使 head 0 尺寸校验失败。该实验立即回退，没有提交，也没有保留
任何功能代码。故本轮不能安全地省略 output 0，也没有对 `is_prealloc=0` 作出
未经独立验证的修改。

### 本轮结论与下一步

当前首要瓶颈是 RKNN：`rknn_run` 约 441 ms，占 AI Pipeline 约 78%，其次是
`rknn_inputs_set` 约 62 ms 和 `rknn_outputs_get` 约 50 ms。RGA（约 2.4 ms）
和 Release 后的 CPU 后处理（约 4.2 ms）不是限制 AI FPS 的主要因素。

下一轮应先在不改变模型输入尺寸、阈值、Video/AI 线程和 Overlay/Encode 的前提下，
独立评估安全的 output preallocation 或 RKNN native tensor memory 路径；必须先用
当前 Runtime 的完整输出验证检测正确性和实际收益。若要获得更高 AI FPS，仍需在
单独阶段评估模型/运行时层面的方案，不能用伪造视频时间戳或降低检测阈值替代。

## 2026-08-28：YOLOv5n INT8 模型量化

本轮不重新训练，也不更换 YOLOv5n、视频线程、RGA、Overlay、MPP、RTMP、
confidence=0.25 或 NMS=0.45。转换复用工程现有
`model_convert/rknn_convert/yolov5n.onnx`（SHA-256
`39f0f7e8e5dbb83fd05ebceff1df04662562727c830141d66eb4a108cdcd45dd`），
该文件与现有 YOLOv5 目录中的 ONNX 一致；配套的本地预训练权重为
`model_convert/yolov5/yolov5n.pt`。未从网络下载或重新训练模型。

使用 SDK 自带 RKNN Toolkit2 `1.4.0-22dcfef4`、target `rk3568`、
RGB/NHWC、mean `[0,0,0]`、std `[255,255,255]`、
`asymmetric_quantized-8`、`normal`、`channel`。校准集从
`/home/jzl/RK3568/workspace/mediamtx/test.mp4` 的 795 帧中均匀选取 80 张，
约每秒一张，避免连续重复帧。新文件 `model/yolov5n_640_int8.rknn` 没有覆盖
FP16 模型。

在相同 600 输出帧的 RK3568 实时 A/B 中：

| Metric | 640 FP16 | 640 INT8 |
|---|---:|---:|
| 模型大小 | 4,558,838 bytes | 2,445,879 bytes |
| `rknn_inputs_set` | 61.699 ms | 1.080 ms |
| `rknn_run` | 443.196 ms | 252.250 ms |
| `rknn_outputs_get` | 51.055 ms | 43.125 ms |
| RKNN API total | 555.954 ms | 296.459 ms |
| AI Pipeline total | 566.739 ms | 307.460 ms |
| AI FPS | 1.765 | 3.246 |
| Video FPS | 9.950 | 9.947 |
| CPU | 53% | 44% |
| Max RSS | 264,672 KB | 215,792 KB |

INT8 的 Runtime 输入为 INT8/NHWC/AFFINE（scale=0.00392157，zp=-128），
三个 YOLO 检测头也是 INT8/AFFINE；现有 `want_float=1` 后处理路径保持不变。
`rknn_run` 降低 43.1%，AI Pipeline total 降低 45.7%，AI FPS 提升 83.9%，
而 Video FPS 基本不变。INT8 检测抽样持续出现 person、car、truck，框坐标正常，
未见 NaN、inf 或异常框。FP16 基线抽样出现 bird；INT8 对 bird 的专项观察见下一节。
由于 AI 队列只保留新帧，107 个 FP16 样本与 196 个 INT8 样本不是相同 source PTS
的逐帧精度比较。

## 2026-08-28：YOLOv5n 320×320 INT8

仅在 640 INT8 通过后进行本阶段。没有重新训练：使用同一份本地
`model_convert/yolov5/yolov5n.pt` 预训练权重，由现有 YOLOv5 导出脚本重新导出
静态 320×320 ONNX。RKNN Toolkit2 1.4.0 实测不支持导出的 opset 13，因此重新以
opset 12 导出；这只解决 Toolkit 格式兼容性，不改变网络、类别或阈值。320 INT8
复用同一视频均匀抽取的 80 张校准图和相同量化配置。

工程仅修改 YOLO 原始 detection head 的 grid 推导：从实际 output element count
推导 grid，并按模型 input width/height 计算 x/y stride。RGA 输入尺寸继续来自
RKNN tensor 属性，故自动变为 320×320；坐标仍映射至原始 768×576 视频并由既有
Overlay 绘制。

| Metric | 640 FP16 | 640 INT8 | 320 INT8 |
|---|---:|---:|---:|
| `rknn_run` | 443.196 ms | 252.250 ms | 63.308 ms |
| `rknn_inputs_set` | 61.699 ms | 1.080 ms | 0.390 ms |
| `rknn_outputs_get` | 51.055 ms | 43.125 ms | 7.060 ms |
| RKNN API total | 555.954 ms | 296.459 ms | 70.763 ms |
| AI Pipeline total | 566.739 ms | 307.460 ms | 73.792 ms |
| AI FPS | 1.765 | 3.246 | 5.982 |
| Video FPS | 9.950 | 9.947 | 9.953 |
| CPU | 53% | 44% | 18% |
| Max RSS | 264,672 KB | 215,792 KB | 119,808 KB |
| RKNN 模型大小 | 4,558,838 bytes | 2,445,879 bytes | 2,316,214 bytes |

320 INT8 Runtime 输入为 INT8/NHWC/AFFINE（scale=0.00392157、zp=-128）；output
0 为 6300×85，三个原始 head 为 3×40×40×85、3×20×20×85、3×10×10×85，均为
INT8/AFFINE。600 输出帧实测获得 361 次 AI 推理、3,137 个检测；person、car、truck
持续正常，坐标范围正确，未见 NaN、inf 或错误框。320 相对 640 INT8 的
`rknn_run` 再降低 74.9%，AI total 再降低 76.0%，AI FPS 提升 84.3%。

小目标 bird 的历史抽样仅说明异步运行未选择完全相同的 source PTS，不能量化为漏检率。

## 2026-08-28：默认模型结论

项目不重新训练模型，继续使用已有 YOLOv5n 预训练模型，并通过 SDK 自带 RKNN
Toolkit2 完成 INT8 量化。当前默认模型确定为 `model/yolov5n_320_int8.rknn`：输入尺寸
由 640×640 降至 320×320，RGA 从 RKNN tensor 属性适配输入尺寸，YOLO detection head
grid 从 output tensor 推导，坐标继续映射到原视频后由 Overlay 绘制。640 FP16 和 640
INT8 模型及其转换能力保留为历史 Benchmark 对照。

标准回归输入固定为 `/home/jzl/RK3568/workspace/mediamtx/test.mp4`。此视频的实际
检测回归对象是 person 和 car，要求类别、置信度、框坐标、Overlay 和实时输出均正常。
此前 bird 的抽样观察不再作为该视频的模型精度判断依据。

当前推荐配置的标准实测为 Video Output FPS 约 9.95、AI FPS 约 5.98、`rknn_run`
约 63.3 ms、AI Pipeline total 约 73.8 ms；相对 640 INT8，320 INT8 的 AI FPS 实测
提高 84.3%，同时保持约 10 fps 的视频输出。该结论只代表本项目的固定视频、模型、
阈值和 RK3568 环境，不替代独立的有标注精度评测。

### 默认模型收尾回归

继续使用上述固定环境和 `max-frames=600` 的实际板端回归结果如下；此项不是新的性能
实验，只验证默认模型切换后的完整链路。

| 指标 | 实测值 |
|---|---:|
| Video Output FPS | 9.985 |
| AI FPS | 5.946 |
| `rknn_run` | 63.234 ms |
| AI Pipeline total | 73.742 ms |
| AI 推理次数 | 357 |
| 视频输出帧 | 600 |
| RGA 输入 | 320×320 RGB888 |
| RGA direct / copied | 357 / 0 |
| 最大 RSS | 122,272 KB |

日志中 person 和 car 持续正常，检测框位于 768×576 源视频范围，未出现 NaN、inf 或
越界框。RK3568 发布到 MediaMTX 的 `live/demo` 已由 Ubuntu 从
`rtsp://127.0.0.1:8554/live/demo` 连续解码 100 帧（约 9.4 秒媒体时间）且无解码错误；
输出包含 Detection Overlay。

## 2026-08-28：网络恢复回归

网络恢复功能未调整模型、阈值、AI 队列容量或 Video/AI 线程结构。固定 `test.mp4` 的
120 输出帧正常回归为 Video 9.901 fps、AI 5.803 fps、AI Pipeline 73.619 ms，未观察到
相对约 10 fps Video / 约 6 fps AI 基线的明显退化。MediaMTX 重启期间的总 FPS 会被人为
断线窗口拉低，不能作为正常吞吐指标；恢复后 Ubuntu 已实际解码新的 `live/demo` 会话。

## 2026-08-28：AI 推理节奏诊断（历史诊断分支）

提交 `9aec9fb` 在不改变模型、阈值、队列容量或线程架构的前提下增加了结束汇总诊断。固定
320 INT8、600 个视频输出帧的实测为：AI Pipeline total=73.551 ms、AI FPS=5.985、AI 推理
开始间隔=167.100 ms；推理完成到重新进入 `waitPop` 仅 0.009 ms，AI 队列驻留平均
0.502 ms。

AI queue 的 push/pop/drop 为 604/361/243，最大深度为 1。相邻入队间隔呈突发与间隙：245
次小于 50 ms、219 次为 50–150 ms、139 次不小于 150 ms，最大 404.697 ms。因此约 74 ms
只表示实际 RGA + RKNN + 后处理时间；推理线程在完成后没有额外 sleep，却会在输入间隙等待
下一帧，并在输入突发时按 capacity=1/drop-oldest 替换旧帧。该记录解释了约 357/600 的 AI
帧数，不将理论 `1 / 单帧耗时` 误写为端到端 AI FPS。

## 2026-08-28：4 路 Shared NPU Scheduler（历史架构探索）

提交 `312166f` 在独立实验分支中验证了一个 RKNN context 的 FIFO Scheduler。该实验不属于
当前 `main`：默认多路仍为各 `StreamPipeline` 自己的 RKNN context。

| 指标 | 4 个独立 context（默认） | 1 个 context Scheduler（实验） |
|---|---:|---:|
| Video FPS / stream | 9.861–9.895 | 9.880–9.888 |
| AI FPS / stream | 5.058–5.171 | 约 3.414 |
| Aggregate AI FPS | 20.460 | 13.657 |
| CPU（单逻辑核=100%） | 86% | 42% |
| Max RSS | 288,416 KB | 193,904 KB |
| 每路 AI Queue dropped | 87–89 | 117–118 |

Scheduler 运行的四路 AI inference 分别为 63、63、62、63，差异最多 1 次；251 个 task
全部成功，`rknn_run` 平均 64.071 ms、RKNN API total=71.640 ms。四路 person/car、Overlay、
MPP H.264、独立 RTMP 输出均正常；Ubuntu 对四路输出各解码 20 帧成功。它将本次 RSS 降低约
32.8%，但四个独立 context 的 Aggregate AI FPS 更高，故当前选择吞吐优先的独立 context。
