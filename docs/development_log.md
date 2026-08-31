# 开发记录

## 里程碑索引

本文件保留模型优化、网络恢复与配置管理的原始详细记录。较早的闭环工作以 Git tag 和当前
代码为准，避免把后续实测数据倒填为早期结果：

| 节点 | 依据 | 结果 |
|---|---|---|
| 初始完整链路 | `functional-v1` / `20d08c8` | FFmpeg 输入、MPP 解码/编码、RGA、RKNN YOLO、Overlay、RTMP 与多路 Pipeline 完成板端功能验收 |
| Reduced-Copy 与背压 | `functional-v1` 记录、性能报告历史基线 | MPP DMA32 → RGA 直接路径、MPP Frame 引用计数、`BoundedQueue` / drop-oldest |
| Overlay 与实时播放修复 | 功能闭环回归、当前 `VideoOverlay` / `RtmpSink` 实现 | 解码参考帧只读、独立 DMA32 Overlay buffer、RTMP 单调时钟时间戳 |
| Video / AI 异步解耦 | `performance-v1` / `a43066e` | 视频输出不再等待 AI 推理，约 1.756 FPS 的串行历史基线提升至约 10 FPS 视频输出 |
| Release 与分段 profiling | `d4e43d2`、`c8a744a` | 固定 `rk3568-release` preset；记录 RGA/RKNN/后处理分段耗时 |
| INT8 与 320 输入 | `ai-int8-v1` / `47ece73` | 默认模型确定为 YOLOv5n 320×320 INT8 |
| Shared NPU Scheduler 探索 | `perf/shared-npu-scheduler` / `312166f` | 单 context 省 CPU/RSS，但四路 Aggregate AI 吞吐低于独立 context；未作为默认合入 |
| AI cadence 分析 | `perf/ai-inference-cadence` / `9aec9fb` | 约 357/600 AI 帧由输入突发与 capacity=1/drop-oldest 解释，不通过积压旧帧制造更高 AI FPS |
| 网络自动恢复 | `reliability-v1` / `16ac222` | RTSP/RTMP 短时断线恢复、IDR/SPS/PPS 恢复播放 |
| 配置驱动启动 | `2175963` | `--config`、多路配置、`run.sh` 与旧 CLI 兼容 |

历史性能数值请以 [性能报告](performance_report.md) 的时间条件和模型配置为准；当前默认配置
只使用 320×320 INT8 结果，不将早期 640×640 基线当作当前性能。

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

## 2026-08-28：RTSP / RTMP 网络断线自动恢复

新增 `feat/network-reconnect`：只对 `rtsp://` 输入启用每秒一次的自动重连；MP4 EOF 保持
正常结束。FFmpeg 4.4.1/Lavf 58.76.100 的 `AVIOInterruptCB` 已用于 RTSP 打开、流信息和
读包，以及 RTMP 打开、header、写包，配合 `stimeout`/`rw_timeout` 的 10 秒上限。

RTSP 断线时先清空两条有界队列及旧 Detection snapshot，并通过重连屏障等待在途 MPP
Frame 引用释放后重建 Decoder。RTMP 写失败不再使 Pipeline 失败；忽略 `SIGPIPE` 后由
FFmpeg 返回错误，Sink 关闭旧连接并低频重试。RTMP 重连成功会请求下一帧 IDR，MPP 保持
每个 IDR 附带 SPS/PPS。

使用固定 `mediamtx/test.mp4` 实机验证：正常单路约 Video 9.90 fps、AI 5.80 fps；停止
RTSP publisher 后程序存活并重连，恢复发布后 Decoder、person/car、Overlay 与 RTMP 恢复。
重启 MediaMTX 时同时出现 RTSP 26 次尝试/1 次成功及 RTMP 1 次尝试/1 次成功；Ubuntu 从
恢复后的 `rtsp://127.0.0.1:8554/live/demo` 拉取并解码 5 秒成功。短双路检查中停止
stream-a 后它重连 18 次并恢复，stream-b 持续输出 300 帧（Video 9.924 fps、AI 6.015 fps），
未受影响。

## 2026-08-28：配置文件、多路配置管理与一键启动

新增 `feat/config-management`，目标是复用既有 `PipelineManager` 和 `PipelineConfig`，为
单路/多路启动增加易用入口，而不修改 Video/AI Pipeline、MPP、RGA、RKNN、Overlay 或网络
重连逻辑。

- 环境检查：ARM64 sysroot 中未发现 `yaml-cpp` 或 `libyaml`，因此没有引入新的板端依赖。
- 实现：新增 `ConfigLoader`，只读取项目固定 schema：`model`、`labels`、`max_frames`、
  `queue_capacity` 和 `streams`；每路 stream 为 `name`、`input`、`output`。该实现明确不是
  通用 YAML parser，未知字段、重复字段、缺失字段、非法整数和不完整 stream 都会在启动
  Pipeline 前以带行号的错误退出。
- 入口：`main` 支持 `--config <path>`；配置模式和原位置参数/`--stream` CLI 互斥，原有 CLI
  参数语义不变。每个已解析 stream 仍交给既有 `PipelineManager`，重复 name/output 检查仍由
  Manager 统一完成。
- 配置：`config/config.yaml` 是可用的单路默认配置，`config/config_multi.yaml` 展示双路配置；
  `run.sh` 切换到项目根目录，检查可执行文件和默认配置后执行默认 `--config` 命令。

RK3568 回归使用固定 `mediamtx/test.mp4` 的循环 RTSP 输入完成。`./run.sh`/单路 config
启动后，camera0 正常加载 320×320 INT8，person/car 和 Overlay 正常，约 22 秒处理 210 个
视频输出帧和 120 次 AI 推理（约 Video 10 fps、AI 6 fps），RTMP `live/demo` 正常。双路
`config_multi.yaml` 正确创建 camera0/camera1，各自输入/输出独立，检测与 Overlay 正常。
旧位置参数单路回归为 Video 9.390 fps、AI 6.700 fps（30 帧）；旧 `--stream` 双路回归为
cli0 Video 9.472/AI 6.018 fps、cli1 Video 9.008/AI 6.192 fps（各 20 帧）。

## 2026-08-31：动态多路 Mosaic 合成与单路推流

新增 `feat/mosaic-output`，实现面向最终展示的动态 N 路 Mosaic 模式，而不替换稳定的每路
Video/AI Pipeline。`mosaic.enabled: true` 时配置的 stream 只包含 name/input；每路继续使用
各自的 MPP Decode、RGA、RKNN 320 INT8、Detection snapshot 与 Overlay，但不再创建本路
Encoder/Sink。`MosaicCompositor` 接收每路最新的 Overlay NV12 snapshot，按
`cols=ceil(sqrt(N))`、`rows=ceil(N/cols)` 计算布局，保持比例缩放、黑边补齐后合成至一个
1024×768 NV12 双缓冲画布；随后仅由一组 MPP H.264 Encoder 和 RtmpSink 发布到
`live/mosaic`。

snapshot 在 compositor 内部拥有 DMA32 buffer，Pipeline 发布时用同步 RGA copy 完成，因此不
保存 MPP 解码 Frame 或裸指针。每路只保留最新 snapshot；输入断开、重连屏障和 Pipeline
退出均 invalidate 对应 tile，使其立即黑屏，其他 tile/合成编码继续运行，恢复后由新图像替换。

RK3568 使用固定 `mediamtx/test.mp4` 循环 RTSP 输入完成 1/2/3/4 路验证（未测试超过 4 路）：
布局实际分别为 1×1、2×1、2×2、2×2，输出均为 H.264 1024×768、10/1 fps，Ubuntu 从
`rtsp://127.0.0.1:8554/live/mosaic` 实际拉取并解码 40 帧成功。4 路运行期间 MPP encoder
仅初始化一次，Mosaic 输出稳定记录约 10.00 fps；板端采样为 CPU 77.6%、RSS 72,036 KB。
person/car 检测日志、Overlay snapshot 和各 stream 独立 PTS 均正常。短暂停止 input2 后，
其 tile 失效、其余三路和 Mosaic 输出继续；重新发布后 camera2 在第 4 次重试成功打开 RTSP
并重建 Decoder。MediaMTX 重启期间，所有输入及 Mosaic RTMP 均进入重连路径，Mosaic RTMP
成功重新连接并请求 IDR；该受控短窗口未扩展为长期恢复压力测试。
