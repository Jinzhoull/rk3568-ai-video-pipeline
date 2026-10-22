# 实际板端测量表（自动从原始JSON/日志提取）

日期2026-10-20。每路数字按stream0/1/2/3排列；CPU单核100%，RSS为进程VmHWM。
FPS来自预热5秒后的30秒steady_clock计数窗口。输入列为板端H.264过滤包率，
本轮固定无B帧测试源下与decoded计数核对；不泛化为任意RTSP的packet=frame。

| 路数×档位 | 输入包FPS/路 | 解码FPS/路 | 快照FPS/路 | AI FPS/路 | 聚合AI | 合成写出FPS | CPU% | RSS KiB | 管线 | tile达95% |
|---|---|---|---|---|---|---|---|---|---|---|
| 1x15 | 15.00 | 14.97 | 14.97 | 13.47 | 13.47 | 15.00 | 61.4 | 30512 | 通过 | 是 |
| 1x20 | 19.97 | 19.97 | 19.97 | 13.37 | 13.37 | 20.00 | 67.2 | 30712 | 通过 | 否 |
| 1x25 | 25.00 | 25.00 | 25.00 | 13.40 | 13.40 | 25.00 | 74.4 | 30680 | 通过 | 是 |
| 1x30 | 30.00 | 30.00 | 30.00 | 13.37 | 13.37 | 30.00 | 78.8 | 30384 | 通过 | 是 |
| 2x15 | 15.00/15.00 | 15.00/15.00 | 15.00/15.00 | 9.10/9.10 | 18.20 | 15.00 | 98.8 | 45108 | 通过 | 是 |
| 2x20 | 20.00/20.00 | 20.00/20.00 | 20.00/20.00 | 9.10/9.10 | 18.20 | 20.00 | 110.2 | 44924 | 通过 | 是 |
| 2x25 | 25.00/25.00 | 25.00/25.00 | 25.00/25.00 | 9.07/9.07 | 18.13 | 25.00 | 123.9 | 44348 | 通过 | 是 |
| 2x30 | 30.00/30.00 | 30.00/30.00 | 30.00/30.00 | 9.07/9.07 | 18.13 | 30.00 | 135.3 | 44796 | 通过 | 否 |
| 4x15 | 15.00/15.00/15.00/14.97 | 15.00/15.00/15.00/14.97 | 15.00/15.00/15.00/14.97 | 5.33/5.37/5.40/5.33 | 21.43 | 15.00 | 149.3 | 74616 | 通过 | 否 |
| 4x20 | 20.00/20.00/20.00/20.00 | 20.00/20.00/20.00/20.00 | 20.00/19.97/20.00/20.00 | 5.40/5.30/5.30/5.40 | 21.40 | 20.00 | 173.4 | 74656 | 通过 | 是 |
| 4x25 | 25.00/25.00/25.00/25.00 | 25.00/25.00/25.00/25.00 | 25.03/25.03/25.00/25.00 | 5.27/5.40/5.33/5.37 | 21.37 | 24.93 | 197.1 | 72824 | 通过 | 否 |
| 4x30 | 30.00/30.00/30.00/30.00 | 30.00/30.00/30.00/30.00 | 30.03/30.00/30.00/30.00 | 5.30/5.27/5.27/5.20 | 21.03 | 29.60 | 219.6 | 73948 | 通过 | 否 |

管线通过要求输入/decoded/snapshot和合成输出达到目标95%、AI逐路持续工作、
退出正常且输出可解码；tile达95%另列，避免把重复合成帧包装为每路满帧更新。
未获得结果的档位不出现在该表，完整矩阵说明见benchmark_results.md。

## 1x15-window

- 各tile更新FPS：14.93
- Detection源帧到当前视频帧的PTS年龄P95(ms)：200.00
- AI丢旧帧：46；视频丢帧：0
- 视频/AI队列最大深度：1 / 1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 47.777, '/sys/class/thermal/thermal_zone1/temp': 45.0} / {'/sys/class/thermal/thermal_zone0/temp': 51.25, '/sys/class/thermal/thermal_zone1/temp': 47.222}
- Ubuntu实际输出到达FPS：14.968840622554287
- 整机CPU(全机100%)：17.27738899074668
- NPU/RGA平均load(%)：54.41379310344828 / 5
- 窗口首末RSS(KiB)：[29988, 30512]
- 板端输入包最大间隔(ms)：108.02
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 74.227 | 1.232 | 0.435 | 0.382 | 63.566 | 7.091 | 1.402 | 0.057 | 8.060 | 1.293 |

Mosaic compose/encode/write平均(ms)：2.480/5.485/0.488

## 1x20-window

- 各tile更新FPS：18.33
- Detection源帧到当前视频帧的PTS年龄P95(ms)：150.00
- AI丢旧帧：198；视频丢帧：0
- 视频/AI队列最大深度：1 / 1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 48.333, '/sys/class/thermal/thermal_zone1/temp': 46.111} / {'/sys/class/thermal/thermal_zone0/temp': 50.625, '/sys/class/thermal/thermal_zone1/temp': 47.777}
- Ubuntu实际输出到达FPS：19.96866713844107
- 整机CPU(全机100%)：19.698861947455274
- NPU/RGA平均load(%)：53.89655172413793 / 6.172413793103448
- 窗口首末RSS(KiB)：[29924, 30448]
- 板端输入包最大间隔(ms)：62.44
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 74.753 | 1.509 | 0.575 | 0.390 | 63.612 | 7.113 | 1.430 | 0.059 | 8.180 | 1.416 |

Mosaic compose/encode/write平均(ms)：2.479/5.474/0.480

## 1x25-window

- 各tile更新FPS：25.00
- Detection源帧到当前视频帧的PTS年龄P95(ms)：160.00
- AI丢旧帧：348；视频丢帧：0
- 视频/AI队列最大深度：1 / 1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 48.888, '/sys/class/thermal/thermal_zone1/temp': 46.111} / {'/sys/class/thermal/thermal_zone0/temp': 51.25, '/sys/class/thermal/thermal_zone1/temp': 48.333}
- Ubuntu实际输出到达FPS：24.969047333906516
- 整机CPU(全机100%)：22.132416107262177
- NPU/RGA平均load(%)：54.06896551724138 / 8
- 窗口首末RSS(KiB)：[29892, 30680]
- 板端输入包最大间隔(ms)：49.86
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 74.668 | 1.261 | 0.473 | 0.391 | 63.827 | 7.165 | 1.430 | 0.057 | 8.577 | 1.281 |

Mosaic compose/encode/write平均(ms)：2.497/5.514/0.488

## 1x30-window

- 各tile更新FPS：29.97
- Detection源帧到当前视频帧的PTS年龄P95(ms)：166.67
- AI丢旧帧：499；视频丢帧：0
- 视频/AI队列最大深度：1 / 1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 49.444, '/sys/class/thermal/thermal_zone1/temp': 46.666} / {'/sys/class/thermal/thermal_zone0/temp': 52.5, '/sys/class/thermal/thermal_zone1/temp': 48.888}
- Ubuntu实际输出到达FPS：29.966049726790466
- 整机CPU(全机100%)：23.265608865975143
- NPU/RGA平均load(%)：54.06896551724138 / 9
- 窗口首末RSS(KiB)：[29860, 30384]
- 板端输入包最大间隔(ms)：77.23
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 74.671 | 1.294 | 0.523 | 0.391 | 63.773 | 7.139 | 1.434 | 0.057 | 8.133 | 1.272 |

Mosaic compose/encode/write平均(ms)：2.451/5.513/0.482

## 2x15-window

- 各tile更新FPS：15.00/15.00
- Detection源帧到当前视频帧的PTS年龄P95(ms)：266.67/266.67
- AI丢旧帧：177/177；视频丢帧：0/0
- 视频/AI队列最大深度：1/1 / 1/1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 50.0, '/sys/class/thermal/thermal_zone1/temp': 46.666} / {'/sys/class/thermal/thermal_zone0/temp': 52.5, '/sys/class/thermal/thermal_zone1/temp': 49.444}
- Ubuntu实际输出到达FPS：14.959233205017748
- 整机CPU(全机100%)：28.209632637050937
- NPU/RGA平均load(%)：73.85714285714286 / 7
- 窗口首末RSS(KiB)：[43532, 44316]
- 板端输入包最大间隔(ms)：75.96/115.34
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 109.767 | 1.326 | 0.550 | 0.423 | 98.512 | 7.307 | 1.520 | 0.058 | 9.213 | 1.629 |
| stream1 | 109.773 | 1.305 | 0.531 | 0.411 | 98.560 | 7.323 | 1.513 | 0.058 | 9.242 | 1.628 |

Mosaic compose/encode/write平均(ms)：2.772/5.616/0.577

## 2x20-window

- 各tile更新FPS：19.97/19.90
- Detection源帧到当前视频帧的PTS年龄P95(ms)：250.00/250.00
- AI丢旧帧：328/328；视频丢帧：0/0
- 视频/AI队列最大深度：1/1 / 1/1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 50.0, '/sys/class/thermal/thermal_zone1/temp': 47.777} / {'/sys/class/thermal/thermal_zone0/temp': 53.75, '/sys/class/thermal/thermal_zone1/temp': 50.0}
- Ubuntu实际输出到达FPS：19.962463306106713
- 整机CPU(全机100%)：30.645288251382304
- NPU/RGA平均load(%)：73.75 / 9
- 窗口首末RSS(KiB)：[43348, 44132]
- 板端输入包最大间隔(ms)：62.06/61.87
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 109.903 | 1.298 | 0.554 | 0.423 | 98.603 | 7.337 | 1.556 | 0.060 | 9.176 | 1.720 |
| stream1 | 109.936 | 1.313 | 0.543 | 0.422 | 98.650 | 7.351 | 1.519 | 0.061 | 9.157 | 1.744 |

Mosaic compose/encode/write平均(ms)：2.660/5.393/0.515

## 2x25-window

- 各tile更新FPS：24.63/24.70
- Detection源帧到当前视频帧的PTS年龄P95(ms)：240.00/240.00
- AI丢旧帧：478/478；视频丢帧：0/0
- 视频/AI队列最大深度：1/1 / 1/1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 50.625, '/sys/class/thermal/thermal_zone1/temp': 47.777} / {'/sys/class/thermal/thermal_zone0/temp': 54.375, '/sys/class/thermal/thermal_zone1/temp': 50.0}
- Ubuntu实际输出到达FPS：24.971167808062265
- 整机CPU(全机100%)：34.20044982921202
- NPU/RGA平均load(%)：73.92857142857143 / 10.392857142857142
- 窗口首末RSS(KiB)：[43280, 44348]
- 板端输入包最大间隔(ms)：88.42/50.37
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 110.149 | 1.305 | 0.605 | 0.434 | 98.754 | 7.383 | 1.536 | 0.059 | 9.624 | 1.789 |
| stream1 | 110.149 | 1.283 | — | 0.435 | 98.802 | 7.361 | 1.540 | 0.060 | 9.615 | 1.754 |

Mosaic compose/encode/write平均(ms)：3.490/6.145/0.583

## 2x30-window

- 各tile更新FPS：25.03/25.07
- Detection源帧到当前视频帧的PTS年龄P95(ms)：233.33/233.33
- AI丢旧帧：629/628；视频丢帧：0/0
- 视频/AI队列最大深度：1/2 / 1/1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 51.25, '/sys/class/thermal/thermal_zone1/temp': 48.333} / {'/sys/class/thermal/thermal_zone0/temp': 55.0, '/sys/class/thermal/thermal_zone1/temp': 50.625}
- Ubuntu实际输出到达FPS：29.977855252478832
- 整机CPU(全机100%)：37.357638798785544
- NPU/RGA平均load(%)：73.5 / 12
- 窗口首末RSS(KiB)：[43220, 44796]
- 板端输入包最大间隔(ms)：50.26/74.83
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 110.273 | 1.347 | 0.665 | 0.429 | 98.711 | 7.407 | 1.581 | 0.061 | 9.470 | 2.101 |
| stream1 | 110.280 | 1.318 | 0.606 | 0.434 | 98.791 | 7.458 | 1.538 | 0.059 | 9.496 | 2.166 |

Mosaic compose/encode/write平均(ms)：3.434/5.402/0.495

## 4x15-window

- 各tile更新FPS：14.97/15.00/14.97/13.37
- Detection源帧到当前视频帧的PTS年龄P95(ms)：400.00/400.00/400.00/400.00
- AI丢旧帧：289/288/287/289；视频丢帧：0/0/0/0
- 视频/AI队列最大深度：1/1/1/1 / 1/1/1/1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 46.111, '/sys/class/thermal/thermal_zone1/temp': 43.125} / {'/sys/class/thermal/thermal_zone0/temp': 51.25, '/sys/class/thermal/thermal_zone1/temp': 48.333}
- Ubuntu实际输出到达FPS：14.975075415096022
- 整机CPU(全机100%)：40.93855159479364
- NPU/RGA平均load(%)：88.07142857142857 / 13.035714285714286
- 窗口首末RSS(KiB)：[71768, 73348]
- 板端输入包最大间隔(ms)：77.67/80.58/84.28/79.98
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 187.005 | 1.907 | 0.894 | 0.530 | 173.156 | 8.391 | 1.980 | 0.067 | 9.690 | 1.978 |
| stream1 | 185.901 | 1.682 | 0.898 | 0.520 | 172.138 | 8.628 | 1.886 | 0.064 | 9.169 | 1.488 |
| stream2 | 184.774 | 1.673 | 0.892 | 0.528 | 171.328 | 8.252 | 1.931 | 0.063 | 9.695 | 2.063 |
| stream3 | 187.033 | 1.730 | 0.853 | 0.561 | 173.112 | 8.564 | 2.070 | 0.062 | 9.088 | 2.112 |

Mosaic compose/encode/write平均(ms)：5.750/6.395/0.619

## 4x20-window

- 各tile更新FPS：19.87/19.83/19.90/19.90
- Detection源帧到当前视频帧的PTS年龄P95(ms)：400.00/400.00/400.00/400.00
- AI丢旧帧：439/441/442/438；视频丢帧：0/0/0/0
- 视频/AI队列最大深度：1/1/1/1 / 1/1/1/1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 51.25, '/sys/class/thermal/thermal_zone1/temp': 48.888} / {'/sys/class/thermal/thermal_zone0/temp': 56.666, '/sys/class/thermal/thermal_zone1/temp': 52.5}
- Ubuntu实际输出到达FPS：19.96506329402373
- 整机CPU(全机100%)：47.50605084969523
- NPU/RGA平均load(%)：88.07142857142857 / 16.035714285714285
- 窗口首末RSS(KiB)：[72276, 73600]
- 板端输入包最大间隔(ms)：64.58/87.20/87.82/68.43
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 185.384 | 2.181 | 0.847 | 0.561 | 170.625 | 9.036 | 1.976 | 0.062 | 10.873 | 2.475 |
| stream1 | 188.389 | 1.870 | 0.965 | 0.518 | 173.768 | 8.930 | 2.185 | 0.067 | 10.797 | 2.486 |
| stream2 | 188.912 | 2.144 | 0.930 | 0.494 | 174.638 | 8.621 | 1.940 | 0.061 | 10.623 | 2.523 |
| stream3 | 184.893 | 1.760 | 0.846 | 0.498 | 171.292 | 8.369 | 1.884 | 0.064 | 10.360 | 2.213 |

Mosaic compose/encode/write平均(ms)：5.555/6.301/0.807

## final-1

- 各tile更新FPS：19.77/19.76/19.73/19.75
- Detection源帧到当前视频帧的PTS年龄P95(ms)：400.00/400.00/400.00/400.00
- AI丢旧帧：1104/1103/1103/1101；视频丢帧：0/0/0/0
- 视频/AI队列最大深度：2/2/2/2 / 1/1/1/1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 50.0, '/sys/class/thermal/thermal_zone1/temp': 47.777} / {'/sys/class/thermal/thermal_zone0/temp': 56.111, '/sys/class/thermal/thermal_zone1/temp': 53.125}
- Ubuntu实际输出到达FPS：19.983485521946434
- 整机CPU(全机100%)：46.80927142198747
- NPU/RGA平均load(%)：87.3913043478261 / 16.202898550724637
- 窗口首末RSS(KiB)：[72200, 74824]
- 板端输入包最大间隔(ms)：97.38/101.92/101.23/96.42
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 189.056 | 1.905 | 0.997 | 0.560 | 174.490 | 8.771 | 2.126 | 0.078 | 11.502 | 3.112 |
| stream1 | 188.623 | 2.225 | 1.059 | 0.566 | 173.907 | 8.828 | 1.887 | 0.061 | 11.114 | 3.216 |
| stream2 | 188.581 | 2.167 | 0.964 | 0.554 | 174.017 | 8.781 | 1.949 | 0.067 | 11.265 | 3.295 |
| stream3 | 187.651 | 1.954 | 0.927 | 0.511 | 172.999 | 9.117 | 1.993 | 0.063 | 11.009 | 2.943 |

Mosaic compose/encode/write平均(ms)：8.172/9.911/0.828

## final-2

- 各tile更新FPS：19.96/19.97/19.96/19.93
- Detection源帧到当前视频帧的PTS年龄P95(ms)：400.00/400.00/400.00/400.00
- AI丢旧帧：1102/1102/1098/1102；视频丢帧：0/0/0/0
- 视频/AI队列最大深度：1/1/2/2 / 1/1/1/1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 53.125, '/sys/class/thermal/thermal_zone1/temp': 50.0} / {'/sys/class/thermal/thermal_zone0/temp': 58.333, '/sys/class/thermal/thermal_zone1/temp': 53.75}
- Ubuntu实际输出到达FPS：19.99182261989635
- 整机CPU(全机100%)：46.42277487175884
- NPU/RGA平均load(%)：87.55714285714286 / 16.17142857142857
- 窗口首末RSS(KiB)：[72428, 74792]
- 板端输入包最大间隔(ms)：65.33/99.28/99.36/100.56
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 188.361 | 2.094 | 0.964 | 0.561 | 174.010 | 8.591 | 1.957 | 0.069 | 10.721 | 2.750 |
| stream1 | 188.224 | 2.084 | 1.084 | 0.550 | 173.459 | 8.878 | 2.019 | 0.065 | 10.855 | 2.665 |
| stream2 | 186.459 | 2.035 | 1.007 | 0.517 | 171.631 | 9.134 | 1.950 | 0.067 | 10.579 | 2.478 |
| stream3 | 188.223 | 1.853 | 0.931 | 0.503 | 173.918 | 8.852 | 2.012 | 0.072 | 9.627 | 1.887 |

Mosaic compose/encode/write平均(ms)：6.275/7.825/0.796

## final-3

- 各tile更新FPS：19.95/19.93/19.89/19.85
- Detection源帧到当前视频帧的PTS年龄P95(ms)：400.00/400.00/400.00/400.00
- AI丢旧帧：1101/1099/1100/1100；视频丢帧：0/0/0/0
- 视频/AI队列最大深度：1/1/1/2 / 1/1/1/1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 53.75, '/sys/class/thermal/thermal_zone1/temp': 50.625} / {'/sys/class/thermal/thermal_zone0/temp': 58.333, '/sys/class/thermal/thermal_zone1/temp': 53.75}
- Ubuntu实际输出到达FPS：19.98562815088493
- 整机CPU(全机100%)：46.19478984464422
- NPU/RGA平均load(%)：87.82608695652173 / 16.043478260869566
- 窗口首末RSS(KiB)：[72708, 74832]
- 板端输入包最大间隔(ms)：90.16/88.09/100.21/99.28
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 187.655 | 1.929 | 0.891 | 0.522 | 173.368 | 8.815 | 1.955 | 0.083 | 10.951 | 2.521 |
| stream1 | 187.110 | 2.218 | 0.963 | 0.509 | 172.542 | 8.845 | 1.879 | 0.066 | 10.809 | 2.526 |
| stream2 | 187.207 | 2.025 | 0.904 | 0.548 | 172.798 | 8.749 | 2.036 | 0.061 | 10.943 | 2.506 |
| stream3 | 187.372 | 1.992 | 0.931 | 0.565 | 172.963 | 8.762 | 1.993 | 0.084 | 10.587 | 2.419 |

Mosaic compose/encode/write平均(ms)：5.663/6.978/0.792

## 4x25-window

- 各tile更新FPS：23.50/23.83/23.60/20.67
- Detection源帧到当前视频帧的PTS年龄P95(ms)：400.00/400.00/400.00/400.00
- AI丢旧帧：592/588/590/589；视频丢帧：0/0/0/0
- 视频/AI队列最大深度：2/2/2/2 / 1/1/1/1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 52.5, '/sys/class/thermal/thermal_zone1/temp': 49.444} / {'/sys/class/thermal/thermal_zone0/temp': 57.777, '/sys/class/thermal/thermal_zone1/temp': 53.125}
- Ubuntu实际输出到达FPS：24.898699759698925
- 整机CPU(全机100%)：52.72258431916907
- NPU/RGA平均load(%)：87.46428571428571 / 19.857142857142858
- 窗口首末RSS(KiB)：[71232, 72560]
- 板端输入包最大间隔(ms)：77.37/53.41/51.60/55.80
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 190.656 | 2.117 | 1.185 | 0.524 | 175.385 | 9.219 | 2.052 | 0.086 | 10.984 | 3.161 |
| stream1 | 185.365 | 2.136 | 1.096 | 0.614 | 170.515 | 8.982 | 1.886 | 0.065 | 11.003 | 3.141 |
| stream2 | 187.882 | 2.397 | 1.308 | 0.561 | 172.806 | 8.718 | 1.954 | 0.062 | 11.039 | 3.047 |
| stream3 | 186.404 | 1.974 | 0.937 | 0.540 | 171.761 | 9.287 | 1.803 | 0.061 | 9.700 | 2.557 |

Mosaic compose/encode/write平均(ms)：7.122/7.083/0.658

## 4x30-window

- 各tile更新FPS：27.63/27.50/27.50/27.10
- Detection源帧到当前视频帧的PTS年龄P95(ms)：400.00/400.00/400.00/400.00
- AI丢旧帧：741/742/742/744；视频丢帧：0/0/0/0
- 视频/AI队列最大深度：2/1/2/2 / 1/1/1/1
- SoC温度首/末：{'/sys/class/thermal/thermal_zone0/temp': 53.125, '/sys/class/thermal/thermal_zone1/temp': 50.0} / {'/sys/class/thermal/thermal_zone0/temp': 58.888, '/sys/class/thermal/thermal_zone1/temp': 54.375}
- Ubuntu实际输出到达FPS：29.57781956853373
- 整机CPU(全机100%)：58.680484437113485
- NPU/RGA平均load(%)：86.71428571428571 / 23.035714285714285
- 窗口首末RSS(KiB)：[70848, 73476]
- 板端输入包最大间隔(ms)：75.67/44.95/46.32/47.24
- 测量窗口阶段耗时(ms)：

| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |
|---|---|---|---|---|---|---|---|---|---|---|
| stream0 | 188.175 | 2.242 | 1.205 | 0.639 | 172.113 | 9.668 | 2.161 | 0.062 | 11.117 | 3.292 |
| stream1 | 189.286 | 2.523 | 1.198 | 0.564 | 173.217 | 9.437 | 2.144 | 0.070 | 10.884 | 3.373 |
| stream2 | 189.434 | 2.446 | 1.372 | 0.622 | 173.849 | 9.037 | 1.912 | 0.077 | 10.725 | 3.413 |
| stream3 | 192.008 | 2.725 | 1.277 | 0.642 | 175.622 | 9.413 | 2.167 | 0.062 | 10.062 | 2.866 |

Mosaic compose/encode/write平均(ms)：7.711/7.559/0.771

## 最终候选复测

| 运行 | 档位 | 每路AI FPS | 聚合AI | 合成FPS | CPU% | RSS KiB | tile更新FPS |
|---|---|---|---|---|---|---|---|
| final-1 | 4x20 | 5.28/5.29/5.29/5.32 | 21.19 | 20.00 | 174.4 | 74964 | 19.77/19.76/19.73/19.75 |
| final-2 | 4x20 | 5.31/5.31/5.36/5.31 | 21.28 | 20.00 | 173.1 | 74792 | 19.96/19.97/19.96/19.93 |
| final-3 | 4x20 | 5.33/5.35/5.35/5.33 | 21.36 | 20.00 | 173.3 | 75248 | 19.95/19.93/19.89/19.85 |

实际完成复测次数：3；仅三次完整且同档位才计算中位数。

中位数：`{"aggregate_ai": 21.2801, "mosaic_fps": 20.0, "cpu_percent": 173.32918293582958, "rss_kib": 74964, "ai_per_stream": [5.3067, 5.3067, 5.3467, 5.32], "tile_per_stream": [19.9467, 19.9333, 19.8933, 19.8533]}`
