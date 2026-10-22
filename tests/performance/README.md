# 性能测试工具

在 Ubuntu 项目根目录运行 `python3 tests/performance/benchmark.py --help`。
依赖现有 Python3、FFmpeg/ffprobe、SSH/SCP、`../mediamtx/mediamtx`。
板端只需 shell、/proc、awk/sed/cut 和已部署的应用/库，不要求 Python。

详细条件、矩阵、指标边界和命令见 `docs/performance/benchmark_plan.md`。

- `snapshot --out <新目录> --board root@<IP>`：保存真实版本/hash/访问错误。
- `prepare --out <新目录>`：从固定标准test.mp4离线生成四档源，拒绝覆盖。
- `host-smoke --source <MP4> --out <新目录>`：隔离18554端口做10秒Ubuntu工具验证。
- `run --board root@<IP> --streams 1|2|4 --fps 15|20|25|30 --seconds 30|60|75|90
  --sources <生成目录> --out <新目录>`：板端Mosaic诊断测试，默认预热5秒。

`run` 首先检查SSH，无法连接就失败，不启动本地发布进程。可连接后要求板端
应用/模型hash与host一致，不会自动覆盖板端二进制；已有ai_stream_demo进程或
8554/1935占用会失败，不杀用户进程。应用目录可用`--app`指定，publisher地址
用`--host-ip`指定。

输出包括每档配置、源hash、板端环境、每秒/proc采样、Pipeline完整日志、
各RTSP输入与Mosaic实时解码进度/hash及JSON摘要。只有板端实际执行成功后才会
出现该档`results.json`。未执行、缺少summary和异常中断不填0、不自动判通过。

接线前准备版本不增加核心统计，所以AI/decode/queue来自含预热的最终汇总，
不能直接用于宣称去预热窗口统计。逐路精确窗口、检测年龄、queue时间序列、
具名多路profile仍待板端可达后补最小统计。`Mosaic`的每路Video FPS表示发布
snapshot，最终输出是另一个指标。工具默认生成`NEEDS_REVIEW`状态，实际最高
稳定档位需结合这些指标及各tile更新核验确定。

板端恢复后已加入由环境变量启用的`include/benchmark_stats.h`统计版。当前
`run`自动设置5秒预热、30/75秒窗口，`results.json.measurement_windows`为实际
去预热指标；`streams_lifetime`仍保留原含预热summary，不混用。每模块具名，
`buckets`记录逐秒事件数；drop使用`sum`，事件FPS使用`rate`，耗时使用`avg`。
`detection_age_ms.p50/p95`才是真实采样分位数，其他项未实现分位数，不使用占位0。
新增tile generation计数区分快照更新与复用，但不代表视频原片有对应数量的
独立运动画面。生成表格：`python3 tests/performance/summarize.py`。

测试期间只copy预编码源；更高CFR使用重复图像，不能视为更高运动信息。各路
输入观察者在Ubuntu解码而非板端，其计数也不等于板端实际收包/解码计数。

清理使用本次拥有的PID，不采用全局pkill。远端只向`mktemp`专用目录写配置/
日志，原始日志保留便于取证；断网导致无法确认远端清理时，检查
`remote_cleanup.json`与打印出的临时目录，恢复连接后确认app.pid和cmdline。
MediaMTX额外MoQ/HLS/WebRTC/SRT服务关闭，避免无关监听与证书生成。
