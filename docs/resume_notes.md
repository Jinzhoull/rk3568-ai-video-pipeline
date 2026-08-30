# 简历素材

以下内容是可按具体简历版式取用的事实素材，不替代个人项目经历的真实职责说明。

## 项目名称建议

**RK3568 多路 AI 视频分析与实时推流 Pipeline**

## 简短项目描述

在真实 RK3568 / Buildroot 环境使用 C++ 构建多路 AI 视频 Pipeline：完成 H.264 RTSP/MP4
输入、MPP 硬件编解码、RGA 预处理、RKNN YOLOv5n 检测、检测结果 Overlay 与 RTMP 发布，
并实现 Video/AI 异步、Frame 生命周期管理、网络恢复和配置驱动启动。

## 可选简历 Bullet

- 基于 **RK3568、Linux、C++11** 实现多路实时 AI 视频 Pipeline，串联 FFmpeg Demux、MPP
  H.264 硬解/硬编、RGA 预处理、RKNN YOLOv5n、Overlay 和 RTMP/MediaMTX 预览。
- 设计 Video/AI 异步双通路与容量 1 的 drop-oldest AI Queue，使视频输出不再等待 NPU 推理；
  RK3568 实测 Video Output FPS 由串行历史基线 1.756 提升至约 9.95–10。
- 使用 RKNN Toolkit2 将已有 YOLOv5n 预训练模型量化为 INT8 并将输入从 640 降至 320；实测
  `rknn_run` 从 443.196 ms 降至 63.234 ms，AI FPS 从 1.765 提升至 5.946。
- 通过 MPP buffer 引用计数管理跨线程 Frame 生命周期；Overlay 使用独立 DMA32 buffer，避免
  修改 H.264 解码参考帧导致检测框在后续画面污染/累计。
- 完成多路独立 Pipeline、RTSP/RTMP 自动恢复和 YAML 配置启动；四路独立 RKNN context 实测
  Aggregate AI FPS 20.460，Video 9.861–9.895 FPS / stream。

## 可引用的核心数字

| 项目 | 实测值与条件 |
|---|---|
| 默认单路视频输出 | 9.985 FPS；固定 768×576、10 FPS RTSP 循环测试输入 |
| 默认单路 AI | 5.946 FPS；YOLOv5n 320×320 INT8 |
| 默认 `rknn_run` | 63.234 ms |
| 640 FP16 对照 | AI FPS 1.765；`rknn_run` 443.196 ms |
| 默认四路 | Aggregate AI FPS 20.460；Video 9.861–9.895 FPS / stream；CPU 86%；RSS 288,416 KB |

所有数字只适用于项目记录的 RK3568、模型、输入、阈值、队列和测试方式；简历中应保留“实测”
和必要条件，避免将其写成通用设备性能。

## 不建议在简历中声称的内容

- 不声称模型重新训练、拥有独立数据集精度指标或通用 mAP 结论。
- 不声称项目达到量产 NVR、长期稳定性认证、真实摄像头大规模部署或完整音视频系统能力。
- 不把历史 Shared Scheduler 写成当前默认架构；当前默认是独立 RKNN context 的吞吐优先方案。
- 不把约 10 FPS 视频输出写成“AI 每帧 10 FPS”；AI 实测约 5.95 FPS，且采用最新帧优先策略。
