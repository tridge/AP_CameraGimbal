#!/usr/bin/env python3
"""Compare diagnostic replay to PTS-aligned reference rows and time production scans."""
import argparse
import json
import os
from pathlib import Path
import subprocess

import av
import numpy as np


FIELDS = ('bad split detected gap hot threshold mask best x y peak '
          'otsu_dc otsu_sep otsu_n otsu_best us').split()


def load_columns(path):
    with np.load(path) as data:
        return dict(zip(data['cols'], data['feat'].T))


def midpoint(histogram, hot_count, gap):
    hi = len(histogram) - 1 - np.searchsorted(np.cumsum(histogram[::-1]), hot_count)
    lo = hi - gap - 1
    return ((lo + hi + 1) // 2) << 4


def window_peak(pixels, threshold):
    mask = pixels >= threshold
    sums = np.pad(mask.cumsum(0, dtype=np.int32).cumsum(1, dtype=np.int32), ((1, 0), (1, 0)))
    windows = sums[33:, 33:] - sums[:-33, 33:] - sums[33:, :-33] + sums[:-33, :-33]
    y, x = np.unravel_index(windows.argmax(), windows.shape)
    return pixels[y:y+33, x:x+33].max()


def check_recording(key, video, reference, labels, tool, times):
    p4 = load_columns(reference / f'p4_{key}.npz')
    p3 = load_columns(reference / f'p3_{key}.npz')
    pts = labels[key + '/pts']
    bad = labels[key + '/bad']
    compact = labels[key + '/compact']
    contrast = labels[key + '/pc']
    with np.load(reference / f'{key}.npz') as base:
        hist = base['H']
        np.testing.assert_array_equal(base['pts'], pts)
    for rows in (p4, p3):
        np.testing.assert_array_equal(rows['pts'], pts)

    counts = np.zeros(5, dtype=int)  # frames, bad, source, weak, other
    sampled_peaks = 0
    with av.open(str(video)) as container, subprocess.Popen(
            [tool, '--benchmark'], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
        try:
            stream = container.streams.video[0]
            stream.thread_type = 'AUTO'
            for frame in container.decode(stream):
                if frame.pts is None:
                    continue
                pixels = frame.to_ndarray()
                if pixels.shape != (512, 640):
                    continue
                i = counts[0]
                if i >= len(pts) or frame.pts != pts[i] or pixels.dtype != np.uint16:
                    raise ValueError(f'{key} row {i}: unexpected frame at PTS {frame.pts}')
                proc.stdin.write(pixels.astype('<u2', copy=False).tobytes())
                proc.stdin.flush()
                values = proc.stdout.readline().split()
                if len(values) != len(FIELDS):
                    raise ValueError(f'{key} row {i}: incomplete replay output {values}')
                got = dict(zip(FIELDS, map(float, values)))
                expected = dict(bad=int(bad[i]), detected=0)
                if not bad[i]:
                    gap = int(p4['cap_gap'][i]*4)
                    hot = int(p4['cap_nh'][i])
                    threshold = midpoint(hist[i], hot, gap) if gap else 0
                    best = p4['cap_best'][i]
                    expected.update(split=int(gap > 0), detected=int(gap >= 32 and best >= 3),
                                    gap=gap, hot=hot, threshold=threshold, mask=p4['cap_n'][i],
                                    best=best, x=p4['cap_x'][i], y=p4['cap_y'][i],
                                    otsu_dc=p3['t3277_dc'][i], otsu_sep=p3['t3277_sep'][i],
                                    otsu_n=p3['t3277_n'][i], otsu_best=p3['t3277_best'][i])
                    if gap and (sampled_peaks < 3 or i % 1000 == 0):
                        expected['peak'] = window_peak(pixels, threshold)
                        sampled_peaks += 1
                for name, value in expected.items():
                    tolerance = 1e-3 if name in ('x', 'y', 'otsu_dc', 'otsu_sep') else 0
                    if not abs(got[name] - value) <= tolerance:
                        raise ValueError(f'{key} row {i} PTS {frame.pts}: {name}: '
                                         f'got {got[name]}, expected {value}')
                counts[0] += 1
                counts[1] += bad[i]
                detected = expected['detected']
                times[detected].append(got['us'])
                if detected:
                    category = (2 if compact[i] and contrast[i] >= 30 else
                                3 if compact[i] and contrast[i] >= 15 else 4)
                    counts[category] += 1
        finally:
            proc.stdin.close()
        if proc.stdout.read() or proc.wait() or counts[0] != len(pts):
            raise ValueError(f'{key}: incomplete recording or unexpected replay output')
    return counts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--flightdata', type=Path, default=os.environ.get('FLIGHTDATA'),
                        required='FLIGHTDATA' not in os.environ)
    parser.add_argument('--reference', type=Path, required=True)
    parser.add_argument('--tool', type=Path, default=Path(__file__).resolve().parents[1] /
                        'camera_app/build/thermal_detect_replay')
    args = parser.parse_args()
    times = [[], []]
    total = np.zeros(5, dtype=int)
    print('recording frames bad source weak other', flush=True)
    # manifest.json beside the reference rows: {"recordings": {key: path under --flightdata},
    # "totals": [frames, bad, source, weak, other]}
    manifest = json.loads((args.reference / 'manifest.json').read_text())
    with np.load(args.reference / 'all.npz') as labels:
        for key, path in manifest['recordings'].items():
            counts = check_recording(key, args.flightdata / path, args.reference, labels,
                                     args.tool.resolve(), times)
            print(key, *counts, flush=True)
            total += counts
    print('total', *total)
    if 'totals' in manifest:
        np.testing.assert_array_equal(total, manifest['totals'])
    for label, samples in zip(('without detection', 'with detection'), times):
        if not samples:
            print(f'Production {label}: no frames')
            continue
        median, p99 = np.percentile(samples, [50, 99])
        print(f'Production {label}: n={len(samples)}, median={median:.3f} us, p99={p99:.3f} us')


if __name__ == '__main__':
    main()
