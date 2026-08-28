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

检测回归中没有 NaN、inf 或异常框；日志持续出现 person、car、truck、bird 等类别，
坐标保持在 768×576 原视频范围内。INT8 运行完成 196 次推理、共 1,957 个检测；
FP16 为 107 次、1,035 个检测。异步 AI 队列会选择新帧，因此两个计数不表示相同
帧的逐项精度比较；抽样结果未显示明显漏检或误检增加。

结论：阶段一量化有效，保留 INT8 模型并进入 320×320 INT8 输入尺寸实验。
