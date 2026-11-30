#!/usr/bin/env python3
# 读取性能测试输出，整理各场景 FPS、阶段耗时和资源指标。
"""从实际板端结果生成表格/CSV；未完成档位保持缺失，不插值。"""
import csv
import json
from pathlib import Path
import re
import statistics
import sys

sys.path.insert(0, str(Path(__file__).parent))
from benchmark import resources

ROOT = Path(__file__).resolve().parents[2]
RAW = ROOT / 'docs/performance/raw'


def number(window, stream, metric, field='rate'):
    """缺失数据用None，不把未测项伪装为0。"""
    value = window.get(stream, {}).get(metric, {}).get(field)
    return float(value) if value is not None else None


def vector(values, precision=2):
    return '/'.join('—' if value is None else ('%.*f' % (precision, value)) for value in values)


def load_case(directory):
    """只读取真正完成并取得板端日志的case，保留每路而不只聚合。"""
    path = directory / 'results.json'
    if not path.exists():
        return None
    result = json.loads(path.read_text())
    manifest = json.loads((directory / 'manifest.json').read_text())
    windows = result.get('measurement_windows', {})
    if not windows:
        return None
    n, target = manifest['streams'], manifest['target_fps']
    names = ['stream%d' % i for i in range(n)]
    rows = {}
    for metric in ['input_packets', 'decoded', 'snapshot', 'ai_completed']:
        rows[metric] = [number(windows, name, metric) for name in names]
    rows['tile_updates'] = [number(windows, 'mosaic', 'tile%d_updates' % i) for i in range(n)]
    rows['age_p95'] = [number(windows, name, 'detection_age_ms', 'p95') for name in names]
    rows['age_avg'] = [number(windows, name, 'detection_age_ms', 'avg') for name in names]
    for metric in ['ai_drop', 'video_drop']:
        rows[metric] = [number(windows, name, metric, 'sum') for name in names]
    for metric in ['ai_depth', 'video_depth']:
        rows[metric] = [number(windows, name, metric, 'max') for name in names]
    cpu = resources((directory / 'board_resources.txt').read_text() + '\n' +
                    (directory / 'pipeline.txt').read_text(), manifest['warmup_seconds'],
                    manifest['observation_seconds'])
    # results.json本身是日志派生物；修正准备版本遗留的缺项模板，并统一资源口径。
    # 原始pipeline.txt和board_resources.txt始终不改，实际窗口数值也原样保留。
    result['schema_version'] = 2
    result['resources'] = cpu
    result['unavailable'] = [
        'generic board ingress access-unit frame counter (packets recorded separately)',
        'capture-to-display E2E P50/P95', 'separate lock-wait timing',
        'AI skip on shutdown', 'native high-FPS motion/accuracy evaluation']
    path.write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n')
    observations = result['observations_after_warmup']
    output = number(windows, 'mosaic', 'written')
    all_sources_ok = all(o['returncode'] == 0 and o['decoded_frames'] > 0 for o in observations)
    raw = (directory / 'pipeline.txt').read_text()
    error_lines = [line for line in raw.splitlines() if re.search(r'failed:|invalid frame|discarded|disconnected|NaN', line, re.I)]
    base_ok = (result['board_exit'] == 0 and all_sources_ok and output is not None and
               output >= target * .95 and len(result['streams_lifetime']) == n)
    for metric in ['input_packets', 'decoded', 'snapshot']:
        base_ok = base_ok and all(v is not None and v >= target * .95 for v in rows[metric])
    base_ok = base_ok and all(v is not None and v > 0 for v in rows['ai_completed'])
    complete = all(float(value) >= manifest['warmup_seconds'] + manifest['observation_seconds']
                   for value in re.findall(r'\[bench:[^]]+\] window=\d+ warmup=\d+ covered=([\d.]+)', raw))
    base_ok = base_ok and complete and not error_lines
    tile_ok = all(v is not None and v >= target * .95 for v in rows['tile_updates'])
    return {'case': directory.name, 'streams': n, 'target': target, 'rows': rows,
            'mosaic_fps': output, 'observer_fps': observations[-1].get('steady_observer_rate_fps'),
            'resources': cpu, 'aggregate_ai': sum(v for v in rows['ai_completed'] if v is not None),
            'transport_pass': bool(base_ok), 'all_tiles_95_percent': tile_ok,
            'error_lines': error_lines, 'windows': windows,
            'temperature_first': cpu['temperature_first_c'], 'temperature_last': cpu['temperature_last_c']}


def generate():
    """每次重建派生结果，原始run目录与旧性能报告从不覆盖。"""
    cases = [item for item in (load_case(p) for p in sorted(RAW.glob('*-window'))) if item]
    repetitions = [item for item in (load_case(p) for p in sorted(RAW.glob('final-*'))) if item]
    with open(ROOT / 'docs/performance/measurements.csv', 'w') as output:
        writer = csv.writer(output)
        writer.writerow(['case', 'streams', 'target', 'stream', 'board_input_packets_fps',
                         'decoded_fps', 'snapshot_fps', 'ai_fps', 'tile_updates_fps',
                         'mosaic_written_fps', 'cpu_single_core_100', 'max_rss_kib',
                         'ai_drop', 'video_drop', 'detection_age_p95_ms'])
        for case in cases + repetitions:
            for i in range(case['streams']):
                row = case['rows']
                writer.writerow([case['case'], case['streams'], case['target'], i,
                    row['input_packets'][i], row['decoded'][i], row['snapshot'][i],
                    row['ai_completed'][i], row['tile_updates'][i], case['mosaic_fps'],
                    case['resources']['process_cpu_single_core_100_percent'],
                    case['resources']['max_rss_kib'], row['ai_drop'][i], row['video_drop'][i],
                    row['age_p95'][i]])
    lines = ['# 实际板端测量表（自动从原始JSON/日志提取）', '',
             '日期2026-10-20。每路数字按stream0/1/2/3排列；CPU单核100%，RSS为进程VmHWM。',
             'FPS来自预热5秒后的30秒steady_clock计数窗口。输入列为板端H.264过滤包率，',
             '本轮固定无B帧测试源下与decoded计数核对；不泛化为任意RTSP的packet=frame。', '',
             '| 路数×档位 | 输入包FPS/路 | 解码FPS/路 | 快照FPS/路 | AI FPS/路 | 聚合AI | 合成写出FPS | CPU% | RSS KiB | 管线 | tile达95% |',
             '|---|---|---|---|---|---|---|---|---|---|---|']
    for case in sorted(cases, key=lambda c: (c['streams'], c['target'])):
        rows, cpu = case['rows'], case['resources']
        lines.append('| %dx%d | %s | %s | %s | %s | %.2f | %.2f | %s | %s | %s | %s |' % (
            case['streams'], case['target'], vector(rows['input_packets']), vector(rows['decoded']),
            vector(rows['snapshot']), vector(rows['ai_completed']), case['aggregate_ai'],
            case['mosaic_fps'], vector([cpu['process_cpu_single_core_100_percent']], 1),
            cpu['max_rss_kib'], '通过' if case['transport_pass'] else '未通过',
            '是' if case['all_tiles_95_percent'] else '否'))
    lines += ['', '管线通过要求输入/decoded/snapshot和合成输出达到目标95%、AI逐路持续工作、',
              '退出正常且输出可解码；tile达95%另列，避免把重复合成帧包装为每路满帧更新。',
              '未获得结果的档位不出现在该表，完整矩阵说明见benchmark_results.md。', '']
    for case in sorted(cases + repetitions, key=lambda c: (c['streams'], c['target'], c['case'])):
        rows = case['rows']
        lines += ['## ' + case['case'], '',
                  '- 各tile更新FPS：' + vector(rows['tile_updates']),
                  '- Detection源帧到当前视频帧的PTS年龄P95(ms)：' + vector(rows['age_p95']),
                  '- AI丢旧帧：' + vector(rows['ai_drop'], 0) + '；视频丢帧：' + vector(rows['video_drop'], 0),
                  '- 视频/AI队列最大深度：' + vector(rows['video_depth'], 0) + ' / ' + vector(rows['ai_depth'], 0),
                  '- SoC温度首/末：' + str(case['temperature_first']) + ' / ' + str(case['temperature_last']),
                  '- Ubuntu实际输出到达FPS：' + str(case['observer_fps']),
                  '- 整机CPU(全机100%)：' + str(case['resources']['system_cpu_all_cores_100_percent']),
                  '- NPU/RGA平均load(%)：' + str(case['resources']['npu_load_mean_percent']) + ' / ' + str(case['resources']['rga_load_mean_percent']),
                  '- 窗口首末RSS(KiB)：' + str(case['resources']['window_rss_first_last_kib']),
                  '- 板端输入包最大间隔(ms)：' + vector([number(case['windows'], 'stream%d' % i, 'input_interval_ms', 'max') for i in range(case['streams'])]),
                  '- 测量窗口阶段耗时(ms)：', '',
                  '| 流 | AI total | RGA resize | RGA color | inputs_set | run | outputs_get | YOLO候选 | NMS | Overlay | publish |',
                  '|---|---|---|---|---|---|---|---|---|---|---|']
        for i in range(case['streams']):
            name = 'stream%d' % i
            values = [(name, 'ai_total_ms'), (name + '.rga', 'resize_ms'),
                      (name + '.rga', 'color_ms'), (name + '.rknn', 'inputs_set_ms'),
                      (name + '.rknn', 'run_ms'), (name + '.rknn', 'outputs_get_ms'),
                      (name + '.rknn', 'candidate_ms'), (name + '.rknn', 'nms_ms'),
                      (name, 'overlay_ms'), (name, 'publish_ms')]
            lines.append('| ' + name + ' | ' + ' | '.join(
                vector([number(case['windows'], module, metric, 'avg')], 3)
                for module, metric in values) + ' |')
        lines += ['', 'Mosaic compose/encode/write平均(ms)：' + vector([
                  number(case['windows'], 'mosaic', metric, 'avg')
                  for metric in ['compose_ms', 'encode_ms', 'write_ms']], 3), '']
    if repetitions:
        lines += ['## 最终候选复测', '',
                  '| 运行 | 档位 | 每路AI FPS | 聚合AI | 合成FPS | CPU% | RSS KiB | tile更新FPS |',
                  '|---|---|---|---|---|---|---|---|']
        for case in repetitions:
            lines.append('| %s | %dx%d | %s | %.2f | %.2f | %s | %s | %s |' % (
                case['case'], case['streams'], case['target'], vector(case['rows']['ai_completed']),
                case['aggregate_ai'], case['mosaic_fps'],
                vector([case['resources']['process_cpu_single_core_100_percent']], 1),
                case['resources']['max_rss_kib'], vector(case['rows']['tile_updates'])))
        lines += ['', '实际完成复测次数：%d；仅三次完整且同档位才计算中位数。' % len(repetitions)]
        if len(repetitions) == 3 and len({(c['streams'], c['target']) for c in repetitions}) == 1:
            median = {key: statistics.median([c[key] for c in repetitions])
                      for key in ['aggregate_ai', 'mosaic_fps']}
            median['cpu_percent'] = statistics.median([c['resources']['process_cpu_single_core_100_percent'] for c in repetitions])
            median['rss_kib'] = statistics.median([c['resources']['max_rss_kib'] for c in repetitions])
            median['ai_per_stream'] = [statistics.median([c['rows']['ai_completed'][i] for c in repetitions]) for i in range(repetitions[0]['streams'])]
            median['tile_per_stream'] = [statistics.median([c['rows']['tile_updates'][i] for c in repetitions]) for i in range(repetitions[0]['streams'])]
            lines += ['', '中位数：`' + json.dumps(median, ensure_ascii=False) + '`']
    (ROOT / 'docs/performance/measured_tables.md').write_text('\n'.join(lines) + '\n')
    # 细节 windows 在原始JSON中，派生JSON保留用于自动选档/对比的轻量数值。
    for case in cases + repetitions:
        case.pop('windows')
    (ROOT / 'docs/performance/measured_summary.json').write_text(
        json.dumps({'screen': cases, 'repetitions': repetitions}, ensure_ascii=False, indent=2) + '\n')
    print('generated %d screening cases and %d repetitions' % (len(cases), len(repetitions)))


if __name__ == '__main__':
    generate()
