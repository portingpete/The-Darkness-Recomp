"""Report the stationary #128 window. Review the two captures separately."""
import argparse
import math
from pathlib import Path
import re
import statistics
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tools'))
from analyze_frame_drops import qpc_to_ms, read_timeline


def measure(folder, stdout=None):
    meta, rows = read_timeline(folder / 'frames.csv')
    if not rows or meta.get('rows') != str(len(rows)) or meta.get('dropped') != '0':
        raise ValueError('Expected one complete frame timeline with no dropped rows')
    if (meta.get('output'), meta.get('render'), meta.get('target_fps'), meta.get('vsync'),
            meta.get('antialiasing')) != ('1280x720', '1280x720', '60', '0', '0'):
        raise ValueError('Expected the 720p60 street preset')

    log = (stdout or folder / 'stdout.log').read_text(encoding='utf-8', errors='replace')
    match = re.search(
        r'\[InputTest\] pressed key=87 hold=800ms [^\n]+\n'
        r'.*?\[InputTest\] released key=87 elapsed=(\d+)[^\n]*?qpc=(\d+) hz=(\d+)'
        r'.*?\[InputTest\] captured native frame after command 17\b'
        r'.*?\[InputTest\] wait 19 done elapsed=(\d+)'
        r'.*?\[InputTest\] wait 20 done elapsed=(\d+)'
        r'.*?\[InputTest\] captured native frame after command 23\b'
        r'.*?\[InputTest\] script quit\b', log, re.DOTALL)
    if not match or log.count('[InputTest] script quit') != 1:
        raise ValueError('Missing street tape receipts or script exit')
    elapsed, qpc, rate, start, end = map(int, match.groups())
    stamp = qpc_to_ms(meta, qpc)
    if (stamp is None or rate != int(meta['qpc_frequency'])
            or start < elapsed or abs(end - start - 5000) > 100):
        raise ValueError('Input and timeline clocks or hold length disagree')

    offset = stamp - elapsed
    lo, hi = start + offset + 700, end + offset - 700
    if not rows[0]['t_ms'] <= lo < hi <= rows[-1]['t_ms']:
        raise ValueError('Street window lies outside the recorded timeline')
    held = [row for row in rows if lo <= row['t_ms'] <= hi]
    if not held or any(row['world'] != 1 or row['present_not_ok'] or
                       not 0 < row['interval_ms'] < math.inf for row in held):
        raise ValueError('Expected only accepted world frames in the hold')
    if any(b['frame'] != a['frame'] + 1 or b['t_ms'] <= a['t_ms']
           for a, b in zip(held, held[1:])):
        raise ValueError('Repeated, missing or out-of-order frames in the hold')

    intervals = sorted(row['interval_ms'] for row in held)
    p95 = intervals[math.ceil(.95 * len(held)) - 1]
    preloads = (sum(row['preload_uploads'] for row in held)
                if 'preload_uploads' in held[0] else 'unrecorded')
    return (f'{len(held)} frames, {1000 / statistics.mean(intervals):.2f} FPS, '
            f'p95 {p95:.3f} ms, {sum(row["image_uploads"] for row in held)} display uploads, '
            f'{preloads} preloads')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path, help='directory with frames.csv and stdout.log')
    parser.add_argument('--stdout', type=Path, help='alternate path for the input log')
    args = parser.parse_args()
    try:
        print(measure(args.run, args.stdout))
    except (ValueError, KeyError, OSError) as exc:
        parser.error(str(exc))
