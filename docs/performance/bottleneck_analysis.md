# RK3568 性能瓶颈分析

日期：2026-10-20。基于真实板端12档初筛和四路候选复测；完整原始数据见
[测量表](measured_tables.md)、[CSV](measurements.csv)、raw/各case目录。
本轮只增加统计，没有实施性能优化，不将测试条件变化包装成代码提速。

## 1. 先区分三个性能问题

- **接入/视频处理吞吐**：本轮1/2/4路都能处理每路30 FPS的H.264流；
  四路30档各路decoded约30、snapshot约30，合成成功写出29.60 FPS。
- **AI速率**：单路约13.4、双路各9.1、四路各5.2–5.4 FPS，均低于高档Video。
- **每个tile真正更新的频率**：输出canvas每帧重新编码，不等于各路snapshot
  都是新一帧；必须用generation变化另计，不能只看合成FPS或整体hash。

测试源由同一10 FPS原片补帧为15–30 FPS，这验证硬件链路负载，不验证原生
30 FPS独立运动信息或逐帧30 FPS AI。模型、阈值和320输入保持不变。

## 2. 已确认：多context并发下AI增长受NPU/Runtime共享资源限制

同一板端、同一模型、相近输入档位的窗口数据：

| 场景 | 每路AI FPS | Aggregate AI | 典型rknn_run | NPU平均load |
|---|---|---|---|---|
| 单路20 | 13.37 | 13.37 | 63.61 ms | 53.9% |
| 双路20 | 9.10/9.10 | 18.20 | 详见具名profile | 73.8% |
| 四路20 | 5.40/5.30/5.30/5.40 | 21.40 | 详见具名profile | 88.1% |

四路15档run约172–173 ms、AI total约185–187 ms；RGA resize约1.9 ms，
颜色转换约0.9 ms，outputs_get约8.4 ms。AI total主要由run占据。
增加路数后Aggregate AI只呈次线性增长，rknn_run耗时显著增长，结合NPU load
说明主要限制在并发NPU/Runtime执行路径，而非AI线程里额外sleep。

**边界**：rknn_run和Runtime报告run_duration是并发环境的调用/执行时长，
不能进一步断言全部是纯计算，或者把其中所有增长都称为硬件排队；本轮没有
NPU内部任务排队、DDR计数器或逐算子trace。没有单凭CPU利用率下结论。

NPU debugfs频率只读检查为198 MHz；未调频/绑核。是否可提高频率以及温度/
功耗代价不属于本轮已验证优化，CPU当前频率接口也未成功读取。

## 3. 已确认：合成采样会复用旧snapshot，尤其在高FPS/相位抖动下

| 初筛 | 各tile实际新帧更新FPS | 合成写出FPS |
|---|---|---|
| 四路15 | 14.97/15.00/14.97/13.37 | 15.00 |
| 四路20 | 19.87/19.83/19.90/19.90 | 20.00 |
| 四路25 | 23.50/23.83/23.60/20.67 | 24.93 |
| 四路30 | 27.63/27.50/27.50/27.10 | 29.60 |

四路25档Video Queue窗口丢帧为0，decoded和snapshot各25 FPS，但一路tile
只有20.67 FPS。因此该损失发生在latest snapshot发布到合成tick之间，不是
MPP decoder处理不到25，也不是把AI慢误认为视频慢。四路20的短时初筛更均衡，
故选它做三次75秒复测；最终是否能声称每路约20，以复测为准。

对应源码：publish在snapshot_mutex下RGA copy后切换front；compose在固定
tick持同一锁读取最新front，多次publish之间可能没有一次compose，或者一个
front被连续采样。latest策略本来就允许覆盖和重复；精确相位、锁等待、RGA
执行与操作系统调度各占多少，**本轮未分离，不能只把某一项当唯一根因**。
不能因15档某一路更新偏低就断言所有高档更差，实际20档表现更均衡。

## 4. 视频CPU/带宽成本随输入档位上升，但未证明整机CPU耗尽

四路15/20/25/30档进程CPU约149/173/197/220%（单核100%，四核上限约400%）；
整机CPU另按全机100%统计，见逐case资源。RGA平均load约13/16/20/23%。
四路20的整机CPU约47.5%，并未达到全机100%。这些数值不能证明无局部串行
瓶颈，也不能单独证明CPU是瓶颈。

Overlay需要复制完整stride NV12并在CPU画框；Mosaic publish再RGA copy。
四路15时Overlay约9.1–9.7 ms/路/帧，publish约1.5–2.1 ms；compose平均5.75 ms、
encode6.40 ms、write0.62 ms。全部档位更完整的数据在measured_tables.md。
这说明视频路径存在可观的绘制/拷贝开销，但不能删除保护decoder reference
frame的副本来换FPS。没有证据显示平均RTMP write是当前首要瓶颈。

## 5. 低延迟策略确实丢AI旧帧，不能宣称完全无丢帧

四路20初筛每路AI旧帧覆盖438–442，AI Queue最大深度1；Video Queue窗口
丢帧0，深度观测最大1。该组合说明Video/AI确实解耦，不表示每帧都推理。
逐秒事件桶、drop增量、深度观测保存在具名bench记录中；bounded queue不可能
无限增长，但队列“有界”本身不能证明结果新鲜。

四路20的Detection源PTS年龄P95为400 ms。它是当前Video帧与检测来源帧的
视频时间差，**不是capture-to-VLC端到端延迟**；没有计入Mosaic tick、
网络或播放器缓冲。输出30 FPS绝不等于每路30 FPS检测。

RSS为进程采样VmHWM，不包含所有驱动/DMA内存，不能用约70余MiB冒充整机
总内存。候选重复测试的首末RSS、最大值、温度与每路AI均有原始采样，最终
趋势见复测表；本次没有长时内存泄漏或热稳定性认证。

## 6. 下一步建议（本轮未实施）

1. 若目标是提升多路AI更新，优先明确NPU/Runtime并发等待与实际执行的分解，
   补充频率、DDR和NPU任务trace，再决定模型/调度或频率方案。
   当前不能承诺继续加context能线性提高AI。
2. 若目标是减少Mosaic重复，优先记录源到达、publish完成、compose采样的
   单调时间及generation，分离采样相位与锁等待。再评估最小节拍/持锁区调整，
   验收应看每tile新帧FPS、检测年龄、撕裂与生命周期，而不是只看canvas FPS。
3. 若目标是节省CPU，再对Overlay画框/文字和NV12 memcpy分段统计，寻找
   局部加速；必须保留reference frame只读、stride边界和cache同步。
4. 简历先选择已经复测的条件，明确AI异步和实际tile更新；不实施模型更换、
   阈值调参、Worker Pool或大规模线程重构来追求本轮数字。

## 7. 其他观察

RTMP库启动时出现“HandShake: client signature does not match!”告警，但随即
连接/发布成功，后续持续解码与write计数均正常；保留原日志，不把该告警说成
握手失败，也不声称日志没有任何warning。MPP库未取得可靠语义版本号，以实际
库SHA固定版本；RGA API1.9.2、driver1.2.26，RKNN Runtime1.4.0/driver0.9.6。
