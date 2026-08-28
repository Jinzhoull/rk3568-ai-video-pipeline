# 开发记录

## 2026-08-28：YOLOv5n 640×640 INT8 量化

目标是在不修改视频线程、RGA、Overlay、MPP、RTMP、置信度阈值或 NMS 阈值的
前提下，只将现有 YOLOv5n 640×640 FP16 RKNN 转换为 INT8。

- 分支：`perf/yolov5n-int8`
- 重新训练：否。
- 原始模型：工程现有的 `model_convert/rknn_convert/yolov5n.onnx`，其 SHA-256 为
  `39f0f7e8e5dbb83fd05ebceff1df04662562727c830141d66eb4a108cdcd45dd`；它与
  `model_convert/yolov5/yolov5n.onnx` 内容一致，配套的现有预训练权重为
  `model_convert/yolov5/yolov5n.pt`。
- Toolkit：SDK 自带 RKNN Toolkit2 `1.4.0-22dcfef4`；板端 Runtime 1.4.0，
  Driver 0.9.6。
- target platform：`rk3568`。
- 输入预处理：RGB/NHWC，`mean_values=[[0, 0, 0]]`，
  `std_values=[[255, 255, 255]]`，与原 FP16 转换脚本一致。
- 量化：`asymmetric_quantized-8`、`normal`、`channel`。
- 校准数据：从 `/home/jzl/RK3568/workspace/mediamtx/test.mp4` 的 795 帧中全时段
  均匀抽取 80 张 JPEG，约每秒一张。文件位于
  `model_convert/rknn_convert/calibration_640/`，其 `dataset.txt` 含 80 个绝对路径；
  校准图片是生成性实验素材，不纳入 Git。
- 新模型：`model/yolov5n_640_int8.rknn`，不覆盖
  `model/yolov5n.rknn`。

同源 RK3568 600 输出帧 A/B 使用循环 RTSP 输入 `live/input`，源视频固定为
`mediamtx/test.mp4`；队列容量 3、AI 队列容量 1、模型输入 640×640、confidence
=0.25、NMS=0.45。

| 指标 | 640 FP16 | 640 INT8 |
|---|---:|---:|
| `rknn_inputs_set` | 61.699 ms | 1.080 ms |
| `rknn_run` | 443.196 ms | 252.250 ms |
| `rknn_outputs_get` | 51.055 ms | 43.125 ms |
| RKNN API total | 555.954 ms | 296.459 ms |
| AI Pipeline total | 566.739 ms | 307.460 ms |
| AI FPS | 1.765 | 3.246 |
| Video FPS | 9.950 | 9.947 |
| CPU | 53% | 44% |
| Max RSS | 264,672 KB | 215,792 KB |

INT8 Runtime tensor 属性为 INT8/AFFINE：输入 scale=0.00392157、zero point=-128；
三个检测头的 scale/zero point 分别为 0.103937/62、0.091674/51、
0.0824342/37。`want_float=1` 保持不变，由 Runtime 将输出供现有浮点 YOLO
后处理使用。

检测回归中没有 NaN、inf 或异常框；INT8 日志持续出现 person、car、truck，坐标保持
在 768×576 原视频范围内。FP16 基线抽样出现 bird；INT8 对 bird 的专项观察记录在
下一阶段。INT8 运行完成 196 次推理、共 1,957 个检测；FP16 为 107 次、1,035 个
检测。异步 AI 队列会选择新帧，因此两个计数不表示相同帧的逐项精度比较。

结论：阶段一量化有效，保留 INT8 模型并进入 320×320 INT8 输入尺寸实验。

## 2026-08-28：YOLOv5n 320×320 INT8 输入尺寸优化

阶段一通过后，继续使用同一份本地 `yolov5n.pt` 预训练权重，不重新训练。使用现有
YOLOv5 `export.py` 导出静态 320×320 ONNX；SDK Toolkit 1.4.0 实测拒绝 opset 13，
因此使用兼容的 opset 12。该 ONNX 的完整输出为 6300×85，三层原始 detection head
对应 40×40、20×20、10×10。

- 校准数据：仍使用同一 `test.mp4` 均匀抽取的 80 张图，单独保存在
  `model_convert/rknn_convert/calibration_320/`。
- 量化配置：与 640 INT8 相同，即 RKNN Toolkit2 `1.4.0-22dcfef4`、RK3568、
  RGB/NHWC、mean `[0,0,0]`、std `[255,255,255]`、
  `asymmetric_quantized-8`、`normal`、`channel`。
- 工程修改：`RKNNDetector::postprocessRawOutputs()` 不再硬编码 80/40/20；从每个
  output tensor 的元素数推导方形 grid，并按实际模型 input width/height 计算 x/y
  stride。RGA resize 继续通过 `RKNNDetector::inputWidth()`/`inputHeight()` 自动适配，
  Overlay 仍使用原视频坐标。
- 新模型：`model/yolov5n_320_int8.rknn`，不覆盖任何已有模型。

320 Runtime tensor 属性为 INT8/NHWC/AFFINE 输入（scale=0.00392157，zp=-128）；
raw output 0 为 6300×85，三个 detection head 的 shape 分别为
3×40×40×85、3×20×20×85、3×10×10×85，均为 INT8/AFFINE。

| 指标 | 640 FP16 | 640 INT8 | 320 INT8 |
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

320 INT8 相对 640 INT8 将 `rknn_run` 再降低 74.9%，AI Pipeline total 再降低
76.0%，AI FPS 提升 84.3%。标准 600 输出帧运行完成 361 次 320 推理、共 3,137 个
检测；person、car、truck 的类别、置信度和 768×576 原视频坐标范围正常，未出现
NaN、inf 或错误框。

bird 是较小目标，标准抽样的 320 INT8 日志没有打印 bird。为避免把抽样差异当作
精度结论，额外从同一视频约 19.8 秒位置重置 RTSP 输入并运行 120 输出帧：FP16 的
首个可用样本（PTS 210）检测到 bird 0.65；640 INT8（PTS 195）和 320 INT8
（PTS 204）的首个打印样本都未打印 bird。异步队列和 MPP 解码并未选择完全相同的
source PTS，因此该结果证明需要后续逐帧或有标注集的精度验证，不能量化为量化或
320 输入导致的漏检率。

本阶段实验结论：320 INT8 的实测吞吐最高。关于小目标 bird 的观察保留为历史实验记录，
但不将其量化为漏检率或作为模型精度结论。

## 2026-08-28：模型优化收尾与默认模型确认

项目不重新训练模型，继续使用已有 YOLOv5n 预训练模型。RKNN 模型均通过 SDK 自带
RKNN Toolkit2 完成转换；当前默认采用 `model/yolov5n_320_int8.rknn`，即将输入尺寸从
640×640 降至 320×320 后得到的 INT8 模型。640 FP16 与 640 INT8 模型、转换脚本和
Benchmark 记录均保留，用于历史对照，不作为默认运行配置。

标准回归输入固定为 `/home/jzl/RK3568/workspace/mediamtx/test.mp4`。该视频的实际
检测回归对象为 person 和 car：检查类别、置信度、原视频坐标范围、Overlay 与输出流。
此前 bird 的抽样观察不再作为该视频的模型精度判断依据，也不用于阻止 320 INT8 成为
默认模型。

默认配置的已记录实测值为 Video Output FPS 约 9.95、AI FPS 约 5.98、
`rknn_run` 约 63.3 ms、AI Pipeline total 约 73.8 ms。工程不保留 640 硬编码：RGA
从 RKNN tensor 属性取得输入宽高，YOLO grid 从 detection head tensor 推导，检测坐标
按模型输入与原视频尺寸缩放并交由既有 Overlay 绘制。

收尾回归继续使用该固定视频的循环 RTSP 输入，RK3568 实际完成 600 个视频输出帧：
Video Output FPS=9.985、AI FPS=5.946、`rknn_run`=63.234 ms、AI Pipeline
total=73.742 ms。输入 tensor 与 RGA 均确认是 320×320；日志持续检测到 person 和
car，框位于 768×576 源视频范围，未出现 NaN、inf 或越界框。RTMP 发布的 `live/demo`
已由 Ubuntu 通过 RTSP 连续拉取并解码 100 帧（约 9.4 秒媒体时间），Overlay 保持正常。

## 2026-08-28：4 路 Shared NPU Scheduler

目标是在不改变各路 Decode、Video Queue、RGA、Detection snapshot、Overlay、MPP Encode
或 RTMP 的前提下，将多路模式的 RKNN 调用收敛为一个 `RKNNDetector` / 一个 RKNN context。
单路位置参数模式保持既有独立 `RKNNDetector` 路径。

实现新增 `SharedNpuScheduler`：`PipelineManager` 在多路启动前加载一次模型并启动一个 worker；
每路 AI 线程继续完成自己的 RGA 预处理，然后把 RGB888 buffer、源分辨率和 stream 名提交给
FIFO 队列并同步等待结果。worker 是唯一执行 `rknn_inputs_set`、`rknn_run`、
`rknn_outputs_get` 和 YOLO 后处理的线程。每路只有一个在途 Scheduler task，RGA buffer 在
任务完成前不会被复用；每路原有容量 1、drop-oldest 的 AI Queue 保留，因此 NPU 忙时会丢弃
旧 AI Frame 而不会累计历史任务。task 在原 Pipeline 内同步返回，Detection snapshot、PTS、
源分辨率和 Overlay 始终保持按 stream 隔离。关闭 Scheduler 时会取消并唤醒排队 task，随后
join worker，避免悬挂等待。

标准输入固定为 `mediamtx/test.mp4` 的循环 RTSP；每路输出 180 帧、队列容量 3、模型为
320 INT8。优化前保留一次未修改架构基线，优化后只执行一次性能回归：

| Metric | 优化前：4 个 RKNN context | Shared Scheduler：1 个 context |
|---|---:|---:|
| Video FPS / stream | 9.86–9.90 | 9.88–9.89 |
| AI FPS / stream | 5.06–5.17 | 3.414（四路） |
| Aggregate AI FPS | 20.460（各路 steady-state FPS 之和） | 13.657 |
| CPU | 86% | 42% |
| Max RSS | 288,416 KB | 193,904 KB |
| Scheduler 最大队列深度 | 不适用 | 3 |
| 每路 AI Queue dropped | 87–89 | 117–118 |

Shared Scheduler 回归中四路的推理次数为 63/63/62/63，差异最多 1 次；所有 Video Queue
均无丢帧，AI Queue 最大深度均为 1。共享 worker 的 `rknn_run` 平均 64.071 ms，RKNN API
total 平均 71.640 ms，Aggregate AI FPS=13.657。日志持续出现 person 和 car，坐标都处于
768×576 源视频范围；无 NaN、inf、越界框或 Detection 串流。四路均正常退出。

功能验证使用临时 `live/*` MediaMTX 路径：Ubuntu 对 `combined0` 至 `combined3` 四个 RTSP
输出各实际解码 20 帧，均为 H.264、768×576、10 fps，FFmpeg 返回 0。该临时 MediaMTX
配置只用于测试，不写入项目运行配置。

结论：共享架构显著降低本次 4 路 RSS（约 32.8%）和 CPU，但当前 RK3568 Runtime 的四个
独立 context 能获得更高 Aggregate AI FPS。Shared Scheduler 的公平性、内存和 context
所有权目标已达成；是否将其合并为主线默认多路架构，应在吞吐优先还是资源可控之间由项目
目标决定，本轮不自动合并 `main`。
