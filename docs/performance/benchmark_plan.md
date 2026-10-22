# RK3568 性能测试计划

日期：2026-10-20。用途：实习简历的数据核验与瓶颈定位，非产品耐久认证。

更新：用户接好网线后，`root@192.168.50.20` 已恢复连接。当前实际内核为
Linux 5.10.160，4核、3903 MiB RAM；RKNN Runtime 1.4.0/Driver0.9.6，
RGA driver1.2.26。前期不可达证据保留为排障历史，不代表当前状态。

## 固定版本与现状

- 分支 `main`，HEAD `22f0e51e53df701eac87aa5bfc38c850690edcdc`。
- 开始时 `src/main.cpp` 有用户添加的 SIGPIPE 中文注释和空白修改，保留原样。
- Release 实际参数：`-Wall -Wextra -O3 -DNDEBUG -std=gnu++11`，ARM64 GCC 10.3 工具链。
- 可执行文件：`build-release/ai_stream_demo`，SHA-256
  `a786126b2dac8e4433183ede8857cc9a48a51e83bd62d64ee0093c8ca99cd973`。
- 模型：`model/yolov5n_320_int8.rknn`，2,316,214 bytes，SHA-256
  `dc9a7ccdb8469e44d5f95b492b8887e9ba6604ca5242687a7e363fbe1534f6bd`。
- confidence=0.25、NMS IoU=0.45；视频队列容量 3、AI 队列容量 1，均 drop-oldest。
- 目标板已实测：Topeet RK3568、四核 Cortex-A55、3903 MiB、Buildroot2021.11/
  Linux5.10.160；初始可用3697MiB，实际版本/温度/负载证据见board-confirmed及各case。

固定二进制和模型 hash 后再部署。过程中不 pull、切换分支、修改阈值或调频。

实际矩阵改用最小统计版，构建于同一个HEAD+用户注释修改之上；SHA-256为
`dba0428f4d019e767626551736d8f4a7ba5f09c4e8c3f5c0d29278a3c5b705a8`。
原二进制在板端`/tmp/ai-stream-benchmark-baseline-a786126b`保留。
新增`BenchmarkStats`由`AI_BENCHMARK_SECONDS`/`AI_BENCHMARK_WARMUP`启用，
仅统计已有操作，不改模型、线程、队列、MPP/RGA/RKNN参数和重连行为。
每个case保存`source.patch`及新增header文本，避免把未提交代码只记成HEAD。

## 实际架构检查

`src/main.cpp` / `src/config_loader.cpp` 将配置交给 `PipelineManager`。
`StreamPipeline` 每路拥有自己的 `RKNNDetector`，各自 `rknn_init` 创建 context，
当前没有共享 Scheduler。每路 decode 线程通过 FFmpeg demux/Annex-B + MPP 取得
NV12；Video 消费者与 AI 消费者分别取双队列。AI 走 RGA resize/色彩转换、RKNN、
YOLO 后处理，发布 mutex 保护的 latest Detection snapshot。Video 走只读原帧 +
独立 Overlay buffer。Camera 是另一条已存在的 V4L2 NV12 入口，本轮统一使用 RTSP。

Mosaic 模式：每路 Overlay 经过 RGA copy 发布到独立双 buffer snapshot，再由一个
`MosaicCompositor` 在固定节拍下 RGA 合成、单 MPP H.264 编码、FLV/RTMP 输出。
`snapshot_mutex_` 覆盖 publish 和 compose 的 RGA 操作。源码确认了功能存在，
不等同于本轮实机功能验收。

## 测试源与档位

唯一原始视频 `/home/jzl/RK3568/workspace/mediamtx/test.mp4`：
H.264、768×576、10/1 FPS、795 帧、79.5 秒，主要检测目标 person/car。
原文件 SHA-256：`1fa008d32b20b08c84b0b301fbcb0cc158af9a1618865ede4171951166ca513d`。

离线生成 15/20/25/30 FPS CFR H.264 Baseline 无 B 帧测试源，固定 CRF=20、
GOP=2 秒、原分辨率/内容/时长。测试期间 publisher 仅 `-re -c:v copy` 循环发布，
不实时软件转码。生成与 probe 清单位于 `../mediamtx/benchmark-20261020/`。

**原片只有 10 FPS，升帧使用重复图像，不产生额外运动信息。** 此矩阵用于测试
更多真实 H.264 packet、解码帧、RGA/Overlay/编码调用的链路负载，不能表述为
“已验证 30 FPS 原生独立运动画面/精度”。预编码文件的 FPS 元数据只能验证文件，
实时输入还必须用观察者的解码帧数及单调墙钟验证。

主矩阵使用 Mosaic 1024×768，一个 RTMP 输出；每档将 Mosaic fps 配置为该档目标值，
从而保持输出节奏与候选输入 FPS 相同。画布分辨率、协议、队列、模型、检测参数不变。
原 `config/config_mosaic.yaml` 的 10 FPS 不修改，脚本单独生成每个 case 的配置。

编码器现有CBR target由width*height*fps/8计算，随档位改变；1024×768画布对应
1.475/1.966/2.458/2.949 Mbit/s，GOP保持约2秒。未改实现以强行固定码率，
因此这是实际应用档位比较，不是固定码率的严格单变量实验。

| 路数 | 每路候选输入 FPS | 预热 | 观察 |
|---|---|---|---|
| 1 | 15 / 20 / 25 / 30 | 5 s | 30 s |
| 2 | 15 / 20 / 25 / 30 | 5 s | 30 s |
| 4 | 15 / 20 / 25 / 30 | 5 s | 30 s |

最多 12×35=420 秒，最终四路候选 3×(5+75)=240 秒，总有效窗口约 11 分钟；
初始化、probe、退出等开销单独记录。某档明显掉速可提前停止并保存失败证据，
低档已严重失败时更高档标记“未测/跳过”，不标通过。

## 指标定义与现有观测边界

| 指标 | 数据来源与口径 |
|---|---|
| 实时输入 FPS | 每条输入 RTSP 观察者的实际解码计数差 / monotonic 到达间隔；不是文件 nominal FPS |
| 板端接收帧数 | 当前没有精确 counter，待增最小统计；FFmpeg packet 数不能无条件当帧数 |
| 解码总帧数 | 每路 Pipeline 最终 `decoded`，包括预热；当前缺少精确去预热窗口 FPS |
| 每路 Video FPS | Mosaic 下为发布 snapshot 速率，不是独立编码或各 tile 实际更新 FPS |
| AI FPS / 推理帧数 | 每路 `ai_fps/ai_inference`，按首末完成时刻计，当前为全生命周期含预热 |
| AI 队列 | `ai_dropped/ai_max_queue_depth`；主动丢旧不等于视频丢帧 |
| 视频队列 | `video_dropped/video_max_queue_depth`；仅有最大深度不能证明持续无积压 |
| 最终编码/写出 | `Mosaic summary` 成功写出数；当前没有编码成功但写失败的独立 counter |
| 最终输出 FPS | Ubuntu 对 Mosaic 实时解码进度的单调到达速率，并对照 `output_fps` |
| 分阶段耗时 | 现有 `steady_clock` RGA/RKNN/YOLO/AI total，包含预热；多路日志未逐项带 stream 名 |
| CPU | 进程 `(Δutime+Δstime)/CLK_TCK/Δwall×100%`，单核100%，四核上限约400%；整机 `1-Δ(idle+iowait)/Δtotal`，全机100% |
| RSS | `/proc/PID/status` 的 VmHWM 最大驻留集，KiB；与整机 used memory 区分 |
| 温度与负载 | thermal_zone*/type/temp，devfreq，debugfs rknpu/rkrga load 可读时采样 |
| 检测年龄 | 待测，不以 AI latency 替代；需按来源 time_base 把当前 frame PTS 与 snapshot PTS 差转毫秒 |
| E2E P50/P95 | 未测；需要统一时间戳/时钟与对应帧，不能从 FPS 倒数推导 |

接线前采集器为不改核心源码的诊断准备版本，缺失字段没有填 0。该版本尚不足
自动判定完整验收：板端接收、去预热后的 AI/decoded 窗口、检测年龄、每路 tile 更新、
队列时间序列及编码/Overlay/write 分段耗时仍须在板端可达后补最小统计并验证。
多路无前缀的 `[AI profile]` 必须保留原始日志，不能按打印次序猜测所属流。

板端恢复后的统计版补齐了上述主要缺项：所有模块共用一个进程单调时钟原点，
固定取`[5,35)`或复测`[5,80)`窗口。逐路记录input_packets、decoded、snapshot、
AI completed、drop增量、逐帧队列深度观测、person/car、非法框、RGA/RKNN/YOLO/
Overlay/publish耗时；Mosaic独立记录encoded/written、compose/encode/write和
每tile新snapshot generation更新次数。桶计数给出窗口内每秒事件量，测试结束
才输出，具名profile通过stdout锁避免多路串行段交错。

Detection年龄是`(当前Video帧PTS-最新Detection源PTS)/source_fps*1000`，
此路径的PTS单位由实际VideoSource实现确认是1/fps，非common.h中泛称的毫秒。
报告P50/P95是这项**源视频时间差**，不是capture-to-VLC端到端延迟，且未计入
合成调度、网络、播放器缓冲。其他metric的p50/p95未采样，日志占位0不作分位数使用。
本轮没有精确capture-to-display端到端测量，也没有单独统计退出时AI skip。

## 执行方式

先找出板端真实 IP，指定 `BOARD=root@实际IP`。脚本始终使用显式地址，不依赖失效的别名。

```bash
cd /home/jzl/RK3568/workspace/ai_stream_demo
python3 tests/performance/benchmark.py snapshot \
  --board "$BOARD" --out docs/performance/raw/new-audit
cmake --preset rk3568-release
cmake --build --preset rk3568-release -j4
```

确认板端没有其他应用运行，并对比 hash；需部署时执行以下命令，不覆盖用户配置文件：

```bash
scp -O build-release/ai_stream_demo "$BOARD":/root/apps/ai_stream_demo/ai_stream_demo
ssh "$BOARD" 'cd /root/apps/ai_stream_demo && sha256sum ai_stream_demo model/yolov5n_320_int8.rknn'
```

源文件已于本轮生成，不要在同一目录再次执行 prepare（脚本拒绝覆盖）：

```bash
# 仅首次需要；后续复用已验证文件
python3 tests/performance/benchmark.py prepare \
  --out /home/jzl/RK3568/workspace/mediamtx/benchmark-20261020

# 单个档位，首轮从 4 路 15 FPS 判断多路边界，随后按 1/2/4 路筛选
python3 tests/performance/benchmark.py run --board "$BOARD" \
  --streams 4 --fps 15 --seconds 30 \
  --sources /home/jzl/RK3568/workspace/mediamtx/benchmark-20261020 \
  --out docs/performance/raw/4x15-screen

# 对筛选通过的实际档位执行 3 次，每次使用全新输出目录
for trial in 1 2 3; do
  python3 tests/performance/benchmark.py run --board "$BOARD" \
    --streams 4 --fps "$FPS" --seconds 75 \
    --sources /home/jzl/RK3568/workspace/mediamtx/benchmark-20261020 \
    --out "docs/performance/raw/final-$trial"
done
```

脚本要求 8554/1935 空闲，否则退出；不杀已有 MediaMTX。它自行启动独立配置的
MediaMTX 和每路 copy publisher，SSH 执行 `board_case.sh`。只清理本次启动的 PID，
不会用 `pkill ffmpeg` 影响用户任务。板端临时目录路径会打印，原始日志即使 SCP
失败也可保留。意外断网后本地无法保证远程进程已退出，恢复 SSH 后应检查该目录
`app.pid` 与 `/proc/PID/cmdline` 再停止本次实例。

应用按处理帧数退出，实际脚本`max_frames=(5+测量秒数+5)*目标FPS`。低速配置可能运行
更久，因此宿主超时后标为失败并清理；不能用期望 max_frames 除以计划时间代替
实测 FPS。严重卡住/异常终止可能没有最终 AI 汇总，此项应写“缺失”。

实际统计版脚本使用`max_frames=(5+测量秒数+5)*目标FPS`，多留5秒退出余量，
确保固定统计窗口已结束；这5秒不计入AI/Video窗口指标。资源数据每秒采样，
按应用启动后的相同预热/测量秒数裁切，CPU窗口边界有约1秒采样分辨率。
板端没有getconf，统计版用`sysconf(_SC_CLK_TCK)`实测为100；CPU优先按该值
计算，后备口径使用实际核数和系统tick比例，绝不把宿主CPU指标混入。

## 判定与复测

初筛建议要求每路源、decoded/snapshot 和最终实时输出达到目标的 95%，无持续
输出中断/解码错误，各路 AI 持续完成。95% 是本轮预设判定线，不是已测结论。
AI 不要求等于 Video FPS，但必须给出每路实测速率、年龄和公平性；年龄可接受
上限需结合实际展示场景说明，未采集时不宣称低延迟验收。

复测分别报告三次原值，再对各指标取中位数，保留最差一路；不将先聚合再平均
冒充每路性能。不以总 hash 变化或合成名义 FPS 作为四路实时视觉验收。人工
确认每个 tile 持续变化，必要时以带源标识/帧序号的输入与逐 tile 抽样核验。

本轮不做架构/模型优化。若需新增统计，先保存源码 diff 与二进制 hash，并在
板端验证统计开销；未经验证的统计版结果不得与原二进制混为同一基准。
