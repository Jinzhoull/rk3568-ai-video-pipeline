#!/usr/bin/env python3
# 组织性能测试场景、远端运行及日志收集；具体参数由本脚本命令行解析。
"""RK3568 短时基准工具。只启动/清理自己拥有的测试进程，不更改应用代码。

prepare 离线生成 CFR 源；snapshot 保存可审计证据；run 执行单个 Mosaic 档位。
统计版应用提供具名固定窗口，同时保留含预热的lifetime汇总；两者分开报告，
不会仅凭合成输出帧率自动判定每个子画面满速。
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import signal
import socket
import statistics
import subprocess
import time

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT.parent / 'mediamtx/test.mp4'
SSH_OPTIONS = ['-o', 'BatchMode=yes', '-o', 'ConnectTimeout=6']


def command(args, timeout=30, check=True, **kwargs):
    """参数数组直接传 subprocess；远程 shell 文本单独用 shlex.quote。"""
    return subprocess.run(args, text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, timeout=timeout,
                          check=check, **kwargs)


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def save(path, obj):
    path.write_text(json.dumps(obj, ensure_ascii=False, indent=2) + '\n')


def probe(path):
    return json.loads(command([
        'ffprobe', '-v', 'error', '-select_streams', 'v:0',
        '-show_entries', 'stream=codec_name,width,height,r_frame_rate,avg_frame_rate,nb_frames',
        '-show_entries', 'format=duration', '-of', 'json', str(path)]).stdout)


def snapshot(args):
    """板端不可达时仍保留真实访问错误，host 数据独立标识。"""
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=False)
    evidence = {'test_date': '2026-10-20', 'scope': 'host audit; board not assumed',
                'board_target': args.board, 'source_probe': probe(SOURCE),
                'source_sha256': sha256(SOURCE), 'commands': {}}
    for label, cmd in {
        'branch': ['git', 'branch', '--show-current'],
        'commit': ['git', 'rev-parse', 'HEAD'],
        'status': ['git', 'status', '--short'],
        'user_diff': ['git', 'diff', '--', 'src/main.cpp'],
        'host_network': ['ip', '-br', 'addr'],
        'neighbors': ['ip', 'neigh'],
        'board_access': ['ssh'] + SSH_OPTIONS + [args.board, 'uname -a; cat /proc/cpuinfo; free -m'],
    }.items():
        result = command(cmd, timeout=15, check=False, cwd=ROOT)
        evidence['commands'][label] = {'returncode': result.returncode,
                                      'output': result.stdout}
    evidence['sha256'] = {str(p.relative_to(ROOT)): sha256(p) for p in
                          [ROOT / 'build-release/ai_stream_demo',
                           ROOT / 'model/yolov5n_320_int8.rknn']}
    save(out / 'audit.json', evidence)
    print(out / 'audit.json')


def prepare(args):
    """保持原内容、分辨率、时长；10 FPS 提升为 CFR 只补重复帧，不生成新运动。"""
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for fps in (15, 20, 25, 30):
        target = out / ('test_%dfps.mp4' % fps)
        if target.exists():
            raise RuntimeError('refuse to overwrite: ' + str(target))
        result = command([
            'ffmpeg', '-nostdin', '-hide_banner', '-loglevel', 'warning', '-n',
            '-i', str(SOURCE), '-map', '0:v:0', '-an', '-vf', 'fps=%d' % fps,
            '-c:v', 'libx264', '-preset', 'veryfast', '-crf', '20', '-pix_fmt', 'yuv420p',
            '-profile:v', 'baseline', '-bf', '0', '-g', str(fps * 2),
            '-threads', '2', '-movflags', '+faststart', str(target)], timeout=300)
        (out / ('prepare_%d.txt' % fps)).write_text(result.stdout)
        info = probe(target)
        stream = info['streams'][0]
        if stream['r_frame_rate'] != '%d/1' % fps or stream['avg_frame_rate'] != '%d/1' % fps:
            raise RuntimeError('CFR validation failed: ' + str(target))
        save(out / ('source_%d.json' % fps),
             {'source': str(SOURCE), 'source_sha256': sha256(SOURCE),
              'sha256': sha256(target), 'probe': info,
              'temporal_content_note': '10 FPS source; higher CFR contains duplicated images'})
        print('prepared and probed:', target, flush=True)


def resources(text, warmup, seconds=30):
    """进程单核100%，整机0~100%。原始 tick 和 RSS 都保留，缺项返回 null。"""
    hz_match = re.search(r'(?:CLK_TCK |clk_tck=)(\d+)', text)
    hz = int(hz_match[1]) if hz_match else None
    cores_match = re.search(r'CPU_COUNT (\d+)', text)
    cores = int(cores_match[1]) if cores_match else None
    samples = []
    for block in re.split(r'^SAMPLE ', text, flags=re.M)[1:]:
        lines = block.splitlines()
        sample = {'uptime': float(lines[0]), 'temperatures': {}}
        for line in lines[1:]:
            if line.startswith('cpu '):
                ticks = list(map(int, line.split()[1:9]))
                sample['total'] = sum(ticks)
                sample['idle'] = ticks[3] + ticks[4]
            elif re.match(r'^\d+ \(', line):
                # stat 中 comm 可带空格，以最后一个右括号定位其后的字段。
                fields = line[line.rfind(')') + 2:].split()
                sample['proc'] = int(fields[11]) + int(fields[12])
            elif line.startswith(('VmRSS:', 'VmHWM:')):
                sample[line.split(':')[0]] = int(line.split()[1])
            elif line.startswith('TEMP '):
                _, name, value = line.split()
                sample['temperatures'][name] = int(value) / 1000.0
        npu = re.search(r'NPU load: (\d+)%', block)
        rga = re.search(r'load = (\d+)%', block)
        if npu:
            sample['npu'] = int(npu[1])
        if rga:
            sample['rga'] = int(rga[1])
        samples.append(sample)
    cpu, system = [], []
    for first, last in zip(samples, samples[1:]):
        elapsed = last['uptime'] - samples[0]['uptime']
        if elapsed < warmup or elapsed >= warmup + seconds:
            continue
        dt = last['uptime'] - first['uptime']
        if hz and dt > 0 and 'proc' in first and 'proc' in last:
            cpu.append(100 * (last['proc'] - first['proc']) / hz / dt)
        elif cores and dt > 0 and 'proc' in first and 'proc' in last and 'total' in last and 'total' in first:
            # 板端没有getconf时由/proc/stat的整机累计tick差归一化，核数实测。
            # 该分支结果仍为单逻辑核100%，不是整机100%。
            delta_total = last['total'] - first['total']
            if delta_total > 0:
                cpu.append(100 * cores * (last['proc'] - first['proc']) / delta_total)
        if 'total' in first and 'total' in last and last['total'] > first['total']:
            system.append(100 * (1 - (last['idle'] - first['idle']) /
                                 (last['total'] - first['total'])))
    selected = [s for s in samples if warmup <= s['uptime'] - samples[0]['uptime'] < warmup + seconds]
    return {'process_cpu_single_core_100_percent': statistics.mean(cpu) if cpu else None,
            'system_cpu_all_cores_100_percent': statistics.mean(system) if system else None,
            'max_rss_kib': max((s.get('VmHWM', s.get('VmRSS', 0)) for s in samples), default=None),
            'temperature_first_c': samples[0]['temperatures'] if samples else None,
            'temperature_last_c': samples[-1]['temperatures'] if samples else None,
            'npu_load_mean_percent': statistics.mean([s['npu'] for s in selected if 'npu' in s]) if any('npu' in s for s in selected) else None,
            'rga_load_mean_percent': statistics.mean([s['rga'] for s in selected if 'rga' in s]) if any('rga' in s for s in selected) else None,
            'window_rss_first_last_kib': [selected[0].get('VmRSS'), selected[-1].get('VmRSS')] if selected else None,
            'samples': len(samples)}


def observe(url, seconds, output):
    """同时保留单调到达时刻与解码 hash。不同 hash 不是视觉验收结论。"""
    args = ['ffmpeg', '-nostdin', '-hide_banner', '-loglevel', 'warning',
            '-stimeout', '5000000', '-rtsp_transport', 'tcp', '-i', url,
            '-t', str(seconds), '-map', '0:v:0', '-an', '-vsync', '0',
            '-progress', 'pipe:1', '-stats_period', '1', '-f', 'framemd5', str(output)]
    started = time.monotonic()
    events, errors = [], []
    with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, start_new_session=True) as process:
        # stderr 较少但仍独立消费，避免损坏码流持续报错塞满 pipe。
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            error_reader = pool.submit(process.stderr.read)
            try:
                import select
                deadline = started + seconds + 18
                while process.poll() is None:
                    if time.monotonic() > deadline:
                        raise TimeoutError('observer exceeded wall-clock deadline')
                    if select.select([process.stdout], [], [], 0.2)[0]:
                        line = process.stdout.readline()
                        if line.startswith('frame='):
                            events.append([time.monotonic() - started, int(line.split('=')[1])])
                for line in process.stdout:
                    if line.startswith('frame='):
                        events.append([time.monotonic() - started, int(line.split('=')[1])])
            finally:
                if process.poll() is None:
                    os.killpg(process.pid, signal.SIGTERM)
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        os.killpg(process.pid, signal.SIGKILL)
                errors.append(error_reader.result())
    data = [line for line in output.read_text().splitlines() if line and not line.startswith('#')] if output.exists() else []
    rate = None
    if len(events) > 1 and events[-1][0] > events[0][0]:
        rate = (events[-1][1] - events[0][1]) / (events[-1][0] - events[0][0])
    # 接收器建连/探流时可能积累几帧，首个进度区间会突发吐出。保留该原始速率，
    # 另报排除首个区间后的实际到达速率；不把缓冲突发误判为输入超过目标FPS。
    steady_rate, steady_seconds = None, None
    if len(events) >= 4 and events[-1][0] > events[1][0]:
        steady_seconds = events[-1][0] - events[1][0]
        steady_rate = (events[-1][1] - events[1][1]) / steady_seconds
    result = {'url': url, 'decoded_frames': len(data),
              'startup_inclusive_wall_rate_fps': rate,
              'steady_observer_rate_fps': steady_rate,
              'steady_observed_seconds': steady_seconds,
              'progress_events': events, 'returncode': process.returncode,
              'errors': ''.join(errors), 'visual_acceptance': 'pending',
              'unique_hashes': len({line.rsplit(',', 1)[-1].strip() for line in data})}
    save(output.with_suffix('.json'), result)
    return result


def smoke(args):
    """只验证 Ubuntu 发布/观察工具；结果文件明确标记非 RK3568 性能数据。"""
    out = Path(args.out).resolve()
    out.mkdir(parents=True, exist_ok=False)
    config = out / 'mediamtx.yml'
    config.write_text('logLevel: info\nrtspAddress: :18554\nrtspTransports: [tcp]\n'
                      'rtmp: no\nhls: no\nwebrtc: no\nsrt: no\nmoq: no\npaths:\n  all_others:\n')
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 18554))
    processes = []
    with open(out / 'server.txt', 'w') as server_log, open(out / 'publisher.txt', 'w') as pub_log:
        try:
            processes.append(subprocess.Popen([str(ROOT.parent / 'mediamtx/mediamtx'), str(config)],
                             stdout=server_log, stderr=subprocess.STDOUT, start_new_session=True))
            time.sleep(1)
            processes.append(subprocess.Popen([
                'ffmpeg', '-nostdin', '-hide_banner', '-loglevel', 'warning',
                '-re', '-stream_loop', '-1', '-i', args.source, '-an', '-c:v', 'copy',
                '-rtsp_transport', 'tcp', '-f', 'rtsp', 'rtsp://127.0.0.1:18554/bench/input'],
                stdout=pub_log, stderr=subprocess.STDOUT, start_new_session=True))
            time.sleep(2)
            result = observe('rtsp://127.0.0.1:18554/bench/input', 10, out / 'input.framemd5')
            result['scope'] = 'Ubuntu tool smoke test ONLY; no RK3568 application or NPU ran'
            save(out / 'host_only_result.json', result)
            if result['returncode'] != 0 or result['decoded_frames'] < 2:
                raise RuntimeError('host smoke failed; inspect observer/server logs')
            print(json.dumps(result, ensure_ascii=False, indent=2))
        finally:
            for process in reversed(processes):
                if process.poll() is None:
                    os.killpg(process.pid, signal.SIGTERM)
                    try:
                        process.wait(timeout=4)
                    except subprocess.TimeoutExpired:
                        os.killpg(process.pid, signal.SIGKILL)
                        process.wait()


def run_case(args):
    """运行一个实际板端档位；SSH 不可达时在启动 MediaMTX 前失败。"""
    command(['ssh'] + SSH_OPTIONS + [args.board, 'true'], timeout=10)
    out = Path(args.out).resolve()
    out.mkdir(parents=True, exist_ok=False)
    source = Path(args.sources).resolve() / ('test_%dfps.mp4' % args.fps)
    if not source.is_file():
        raise RuntimeError('run prepare first: ' + str(source))
    # 确认应用、模型与 host 固定版本一致；不覆盖板端部署内容。
    remote_hash = command(['ssh'] + SSH_OPTIONS + [args.board,
        'cd %s && sha256sum ai_stream_demo model/yolov5n_320_int8.rknn && '
        'if pidof ai_stream_demo >/dev/null; then exit 42; fi' % shlex.quote(args.app)]).stdout
    for path in [ROOT / 'build-release/ai_stream_demo', ROOT / 'model/yolov5n_320_int8.rknn']:
        if sha256(path) not in remote_hash:
            raise RuntimeError('board binary/model mismatch; deploy explicitly first: ' + str(path))
    inventory = command(['ssh'] + SSH_OPTIONS + [args.board,
        'uname -a; cat /proc/device-tree/compatible; echo; '
        'cat /proc/cpuinfo; cat /proc/meminfo; uptime; '
        'for d in /sys/class/devfreq/*; do '
        'echo DEVFREQ "$d"; cat "$d/cur_freq" "$d/governor" 2>/dev/null; done; '
        'for d in /sys/class/thermal/thermal_zone*; do '
        'echo THERMAL "$d"; cat "$d/type" "$d/temp" 2>/dev/null; done; '
        'ls -l /sys/kernel/debug/rknpu/load /sys/kernel/debug/rkrga/load 2>/dev/null; '
        'find /usr/lib /lib -name "*rknn*" -o -name "*rga*" -o -name "*mpp*" 2>/dev/null; true'],
        check=False)
    (out / 'board_inventory.txt').write_text(inventory.stdout)
    for port in (8554, 1935):
        with socket.socket() as sock:
            sock.bind(('0.0.0.0', port))  # 已占用则失败，不终止用户的 MediaMTX。
    temp = command(['ssh'] + SSH_OPTIONS + [args.board, 'mktemp -d /tmp/ai-benchmark.XXXXXX']).stdout.strip()
    if not re.fullmatch(r'/tmp/ai-benchmark\.[A-Za-z0-9]+', temp):
        raise RuntimeError('unexpected board temporary directory')
    config = ('model: ./model/yolov5n_320_int8.rknn\nlabels: ./labels.txt\n'
              'max_frames: %d\nqueue_capacity: 3\nmosaic:\n  enabled: true\n'
              '  output: rtmp://%s:1935/bench/mosaic\n  width: 1024\n  height: 768\n'
              '  fps: %d\nstreams:\n' % ((args.warmup + args.seconds + 5) * args.fps,
                                         args.host_ip, args.fps))
    for index in range(args.streams):
        config += '  - name: stream%d\n    input: rtsp://%s:8554/bench/input%d\n' % (index, args.host_ip, index)
    (out / 'case.yaml').write_text(config)
    (out / 'mediamtx.yml').write_text('logLevel: info\nrtspAddress: :8554\nrtspTransports: [tcp]\nrtmpAddress: :1935\nhls: no\nwebrtc: no\nsrt: no\nmoq: no\npaths:\n  all_others:\n')
    save(out / 'manifest.json', {'streams': args.streams, 'target_fps': args.fps,
         'warmup_seconds': args.warmup, 'observation_seconds': args.seconds,
         'board': args.board, 'source_probe': probe(source), 'source_sha256': sha256(source),
         'local_binary_sha256': sha256(ROOT / 'build-release/ai_stream_demo'),
         'app_sha256_output': remote_hash, 'mode': 'mosaic 1024x768; output FPS matches test tier',
         'result_status': 'requires review; lifetime AI summary includes warmup'})
    processes, logs = [], []
    def spawn(argv, name):
        log = open(out / name, 'w')
        logs.append(log)
        proc = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT,
                                start_new_session=True)
        processes.append(proc)
        return proc
    try:
        command(['scp', '-O'] + SSH_OPTIONS + [str(out / 'case.yaml'),
                str(ROOT / 'tests/performance/board_case.sh'), args.board + ':' + temp + '/'])
        spawn([str(ROOT.parent / 'mediamtx/mediamtx'), str(out / 'mediamtx.yml')], 'server.txt')
        time.sleep(1)
        for index in range(args.streams):
            spawn(['ffmpeg', '-nostdin', '-hide_banner', '-loglevel', 'warning',
                   '-re', '-stream_loop', '-1', '-i', str(source), '-map', '0:v:0',
                   '-an', '-c:v', 'copy', '-rtsp_transport', 'tcp', '-f', 'rtsp',
                   'rtsp://127.0.0.1:8554/bench/input%d' % index], 'publisher%d.txt' % index)
        time.sleep(2)
        board = spawn(['ssh'] + SSH_OPTIONS + [args.board,
            'sh %s/board_case.sh %s %s/case.yaml %s %d %d' %
            (temp, shlex.quote(args.app), temp, temp, args.seconds, args.warmup)], 'board_resources.txt')
        # 固定预热从应用启动算起，输出未就绪会由 observer 的连接错误明确反映。
        time.sleep(args.warmup)
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.streams + 1) as pool:
            jobs = [pool.submit(observe, 'rtsp://127.0.0.1:8554/bench/input%d' % i,
                                args.seconds, out / ('input%d.framemd5' % i)) for i in range(args.streams)]
            jobs.append(pool.submit(observe, 'rtsp://127.0.0.1:8554/bench/mosaic',
                                    args.seconds, out / 'mosaic.framemd5'))
            observations = [job.result() for job in jobs]
        board.wait(timeout=args.seconds + 45)
        command(['scp', '-O'] + SSH_OPTIONS + [args.board + ':' + temp + '/pipeline.txt', str(out)])
        pipeline = (out / 'pipeline.txt').read_text()
        summaries = {}
        for line in pipeline.splitlines():
            match = re.match(r'\[([^]]+)\] pipeline (completed|failed): (.*)', line)
            if match:
                summaries[match[1]] = {'status': match[2], **dict(re.findall(r'(\w+)=([^ ]+)', match[3]))}
        windows = {}
        for line in pipeline.splitlines():
            match = re.match(r'\[bench:([^]]+)\] (\w+) count=(.*)', line)
            if match:
                windows.setdefault(match[1], {})[match[2]] = dict(
                    re.findall(r'(\w+)=([^ ]+)', 'count=' + match[3]))
        (out / 'source.patch').write_text(command(['git', 'diff'], cwd=ROOT).stdout)
        header = ROOT / 'include/benchmark_stats.h'
        if header.exists():
            (out / 'benchmark_stats.h.txt').write_text(header.read_text())
        save(out / 'results.json', {'board_exit': board.returncode, 'streams_lifetime': summaries,
             'measurement_windows': windows,
             'observations_after_warmup': observations,
             'resources': resources((out / 'board_resources.txt').read_text() + '\n' + pipeline,
                                    args.warmup, args.seconds),
             'status': 'NEEDS_REVIEW',
             'unavailable': ['generic board ingress access-unit frame counter (packets recorded separately)',
                             'capture-to-display E2E P50/P95', 'separate lock-wait timing',
                             'AI skip on shutdown', 'native high-FPS motion/accuracy evaluation'],
             'note': 'Mosaic snapshot publish FPS is not encoded FPS per stream; inspect raw logs and tile freshness'})
        print(out / 'results.json')
    finally:
        # 只清理本次 PID。先停止远端应用，再停止 publisher 和 server，避免制造重连循环。
        try:
            cleanup = command(['ssh'] + SSH_OPTIONS + [args.board,
                'if test -f %s/app.pid; then p=$(cat %s/app.pid); '
                'if test -r /proc/$p/cmdline && tr "\\000" " " </proc/$p/cmdline | grep -q ai_stream_demo; '
                'then kill -TERM "$p" 2>/dev/null; sleep 1; '
                'if kill -0 "$p" 2>/dev/null; then kill -KILL "$p" 2>/dev/null; fi; '
                'fi; fi' % (temp, temp)], check=False)
            save(out / 'remote_cleanup.json', {'returncode': cleanup.returncode,
                                              'output': cleanup.stdout,
                                              'confirmed': cleanup.returncode == 0})
        except subprocess.TimeoutExpired:
            save(out / 'remote_cleanup.json', {'confirmed': False, 'reason': 'SSH timed out'})
        for proc in reversed(processes):
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGTERM)
                try:
                    proc.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
        for log in logs:
            log.close()
        # 远端日志保留在独立临时目录，host 拷贝失败时也不会丢失诊断证据。
        print('remote evidence directory:', temp)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='action', required=True)
    audit = sub.add_parser('snapshot')
    audit.add_argument('--board', default='root@192.168.50.20')
    audit.add_argument('--out', required=True)
    prep = sub.add_parser('prepare')
    prep.add_argument('--out', required=True)
    host = sub.add_parser('host-smoke')
    host.add_argument('--source', required=True)
    host.add_argument('--out', required=True)
    case = sub.add_parser('run')
    case.add_argument('--board', default='root@192.168.50.20')
    case.add_argument('--host-ip', default='192.168.50.10')
    case.add_argument('--app', default='/root/apps/ai_stream_demo')
    case.add_argument('--sources', required=True)
    case.add_argument('--out', required=True)
    case.add_argument('--streams', type=int, choices=(1, 2, 4), required=True)
    case.add_argument('--fps', type=int, choices=(15, 20, 25, 30), required=True)
    case.add_argument('--warmup', type=int, default=5)
    case.add_argument('--seconds', type=int, choices=(30, 60, 75, 90), default=30)
    args = parser.parse_args()
    {'snapshot': snapshot, 'prepare': prepare, 'host-smoke': smoke, 'run': run_case}[args.action](args)


if __name__ == '__main__':
    try:
        main()
    except subprocess.CalledProcessError as error:
        print(error.stdout or str(error))
        raise SystemExit(error.returncode)
