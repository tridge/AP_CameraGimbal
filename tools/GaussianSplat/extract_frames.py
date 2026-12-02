#!/usr/bin/env python3
"""Extract the frames of an APCG thermal mkv that see a target, with telemetry pose priors.

Writes WORKDIR/images (8-bit contrast-enhanced, for feature matching),
WORKDIR/thermal (16-bit raw radiometric PNG, for training) and WORKDIR/frames.json
(local ENU frame about the target, per-frame camera position/rotation priors).
"""
import argparse
import json
import math
from pathlib import Path
import sys

import cv2
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from splat_common import add_optics_arguments, extraction_optics, thermal_provenance  # noqa: E402
from splat_common import (LocalFrame, camera_rotation, decode_frames, fatal, intrinsics,
                          raw_to_celsius, read_mkv_metadata, terrain_height, triangulate_rays)


def srtm_reference(positions, home_alt, ground_tol=3.0):
    """Takeoff altitude in the SRTM datum. The terrain under a frame on the ground at takeoff height
    cancels SRTM's offset from GPS altitude; a recording that starts airborne has no such frame, so
    the GPS takeoff altitude stands in (the terrain under an airborne frame is not takeoff height)."""
    p = min(positions, key=lambda p: abs(p['alt_relative_m']))
    if abs(p['alt_relative_m']) <= ground_tol:
        return terrain_height(p['lat_e7'] / 1e7, p['lon_e7'] / 1e7)
    print('the recording starts %.0f m above takeoff: terrain heights are taken from the GPS takeoff '
          'altitude, so carry any SRTM offset from GPS altitude' % p['alt_relative_m'])
    return home_alt


def rotate(image, degrees):
    k = (degrees // 90) % 4
    return np.ascontiguousarray(np.rot90(image, k)) if k else image


def feature_image(celsius, clahe):
    lo, hi = np.percentile(celsius, (1, 99))
    # clip hot features so they don't flatten the background texture
    v = np.clip((celsius - lo) / max(hi - lo, 0.5), 0, 1)
    return clahe.apply((v * 255).astype(np.uint8))


def is_blank(raw, meta):
    """Flat frames some cameras emit (e.g. during shutter calibration), sometimes with one hot pixel."""
    p1, p99 = np.percentile(raw, [1, 99])
    return (p99 - p1) * meta.get('temperature_scale_k', 1 / 64) < 0.5


def frame_pose(meta, local):
    t = meta.get('telemetry')
    if not t or not t.get('position') or not t.get('vehicle_attitude') or not t.get('gimbal_attitude'):
        return None
    p = t['position']
    if p.get('alt_amsl_m') is None:
        return None
    centre = local.to_enu(p['lat_e7'] / 1e7, p['lon_e7'] / 1e7, p['alt_amsl_m'])
    return centre, camera_rotation(t)


def project(K, centre, R, point):
    x = R.T @ (point - centre)
    if x[2] <= 0:
        return None
    uv = K @ x
    return uv[:2] / uv[2], x[2]


def locate_hotspot(path, local, K, rotation, hot):
    """Triangulate rays through the hottest pixels of the selected frames."""
    centres, dirs = [], []
    Ki = np.linalg.inv(K)
    for i, meta, raw in decode_frames(path, hot):
        pose = frame_pose(meta, local)
        if pose is None or is_blank(raw, meta):
            continue
        img = rotate(raw, rotation)
        y, x = np.unravel_index(np.argmax(img), img.shape)
        d = pose[1] @ Ki @ np.array([x, y, 1.0])
        centres.append(pose[0])
        dirs.append(d / np.linalg.norm(d))
    if len(centres) < 5:
        return None, len(centres), None
    X, err = triangulate_rays(centres, dirs, K[0, 0])
    return X, len(centres), err


def frame_medians(path, indices):
    blank, medians = set(), {}
    for i, meta, raw in decode_frames(path, set(indices)):
        if is_blank(raw, meta):
            blank.add(i)
        else:
            medians[i] = float(np.median(raw_to_celsius(raw, meta)))
    if not medians:
        fatal('no nonblank frames')
    return blank, medians, float(np.median(list(medians.values())))


def level_shifts(medians, typical):
    """The shift (C) that brings each frame's median scene temperature to the typical one"""
    return {i: typical - m for i, m in medians.items()}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('mkv', type=Path)
    ap.add_argument('workdir', type=Path)
    ap.add_argument('--lat', type=float, required=True, help='target latitude')
    ap.add_argument('--lon', type=float, required=True, help='target longitude')
    ap.add_argument('--target-alt', type=float, default=None,
                    help='target height above takeoff (m); default: locate hotspot, else terrain height')
    ap.add_argument('--no-terrain', action='store_true',
                    help='without a hotspot, put the target at takeoff height instead of the SRTM terrain height')
    ap.add_argument('--no-locate-hotspot', action='store_true',
                    help='do not move the target to the triangulated hottest point')
    ap.add_argument('--hotspot-min-c', type=float, default=60.0,
                    help='minimum frame maximum for hotspot location (after drift correction with --level)')
    ap.add_argument('--hotspot-max-error', type=float, default=60.0,
                    help='reject the hotspot if its median ray error exceeds this (px)')
    ap.add_argument('--rotation', type=int, default=None,
                    help='rotate raw frames by this many degrees (default: mkv rotation_deg; '
                         'use 0 for ZT30 captures encoded with the MT11 default of 180)')
    ap.add_argument('--hfov', type=float, default=None, help='horizontal FOV (default: from metadata)')
    ap.add_argument('--margin', type=float, default=0.1,
                    help='target must project inside the image shrunk by this fraction per side')
    ap.add_argument('--radius', type=float, default=None,
                    help='keep frames whose view axis meets the ground within this of the target (m), '
                         'instead of frames that see the target (for maps)')
    ap.add_argument('--start', type=int, default=0, help='first frame index considered')
    ap.add_argument('--end', type=int, default=None, help='last frame index considered')
    ap.add_argument('--step', type=int, default=1, help='keep every Nth selected frame')
    ap.add_argument('--max-range', type=float, default=2000, help='maximum camera to target distance (m)')
    ap.add_argument('--max-median-dev', type=float, default=15.0,
                    help='skip frames whose median temperature differs from the typical selected frame by more (C)')
    ap.add_argument('--level', action='store_true',
                    help='shift each kept frame so its median temperature matches the typical selected frame, '
                         'for a camera whose readings drift during the recording')
    add_optics_arguments(ap)
    args = ap.parse_args()

    if not args.mkv.exists():
        fatal('no such file: %s' % args.mkv)
    metas = [m for _, _, m in read_mkv_metadata(args.mkv)]
    if not metas:
        fatal('no frames in %s' % args.mkv)
    first = metas[0]
    width, height = first['width'], first['height']
    rotation = first.get('rotation_deg', 0) if args.rotation is None else args.rotation
    if rotation % 180:
        width, height = height, width
    hfov = args.hfov or first.get('hfov_deg') or 24.2
    K = intrinsics(width, height, hfov)

    # takeoff altitude: median of AMSL minus relative altitude
    positions = [m['telemetry']['position'] for m in metas if m.get('telemetry') and m['telemetry'].get('position')
                 and m['telemetry']['position'].get('alt_relative_m') is not None]
    if not positions:
        fatal('no frames carry position telemetry')
    home_alt = float(np.median([p['alt_amsl_m'] - p['alt_relative_m'] for p in positions]))
    local = LocalFrame(args.lat, args.lon, home_alt)
    home_srtm = []  # looked up on first use

    def ground_up(lat, lon):
        """Terrain height above takeoff."""
        if args.no_terrain:
            return 0.0
        if not home_srtm:
            home_srtm.append(srtm_reference(positions, home_alt))
        t = None if home_srtm[0] is None else terrain_height(lat, lon)
        return 0.0 if t is None else t - home_srtm[0]

    target = np.array([0.0, 0.0, ground_up(args.lat, args.lon) if args.target_alt is None else args.target_alt])
    end = len(metas) - 1 if args.end is None else min(args.end, len(metas) - 1)
    level_hotspot = args.level and not args.no_locate_hotspot
    if not args.no_locate_hotspot:
        indices = range(max(0, args.start), end + 1)
        if level_hotspot:
            blank, medians, typical = frame_medians(args.mkv, indices)
            shifts = level_shifts(medians, typical)
            hot = {i for i, shift in shifts.items() if abs(shift) <= args.max_median_dev
                   and 'maximum_c' in metas[i] and metas[i]['maximum_c'] + shift >= args.hotspot_min_c}
        else:
            hot = {i for i in indices if metas[i].get('maximum_c', -300) >= args.hotspot_min_c}
        X, n, err = locate_hotspot(args.mkv, local, K, rotation, hot)
        if X is not None and err > args.hotspot_max_error:
            print('hotspot rays disagree (median %.0f px from %d frames): check --rotation and the gimbal '
                  'yaw convention; keeping the given position' % (err, n))
        elif X is not None:
            print('hotspot from %d frames at ENU %s m (median ray error %.0f px)' % (n, X.round(1), err))
            if args.target_alt is not None:
                X[2] = args.target_alt
            else:
                g = ground_up(*local.to_geodetic(X)[:2])
                if abs(X[2] - g) > 50:
                    print('hotspot is %.0f m from the terrain height; check it' % (X[2] - g))
            if np.linalg.norm(X[:2]) < 300:
                target = X
            else:
                print('hotspot is far from the given position, ignoring it')
    # re-centre the local frame on the target, keeping takeoff altitude as the vertical datum
    t_lat, t_lon, _ = local.to_geodetic(target)
    local = LocalFrame(t_lat, t_lon, home_alt)
    target_up = float(target[2])
    print('target %.7f %.7f, %.1f m above takeoff (%.1f m AMSL)' % (t_lat, t_lon, target_up, home_alt + target_up))

    selected = []
    mx, my = args.margin * width, args.margin * height
    point = np.array([0.0, 0.0, target_up])
    for i in range(args.start, end + 1):
        pose = frame_pose(metas[i], local)
        if pose is None:
            continue
        if args.radius is not None:
            c, axis = pose[0], pose[1][:, 2]
            if axis[2] < -0.1 and np.linalg.norm((c + axis * (target_up - c[2]) / axis[2] - point)[:2]) < args.radius:
                selected.append(i)
            continue
        p = project(K, pose[0], pose[1], point)
        if p is None:
            continue
        (u, v), depth = p
        if mx <= u < width - mx and my <= v < height - my and depth < args.max_range:
            selected.append(i)
    selected = selected[::max(1, args.step)]
    if len(selected) < 3:
        fatal('only %d frames see the target' % len(selected))
    print('%d of %d frames %s (frames %d..%d)' % (len(selected), len(metas),
        'look within %.0f m of the target' % args.radius if args.radius is not None else 'see the target',
        selected[0], selected[-1]))

    images = args.workdir / 'images'
    thermal = args.workdir / 'thermal'
    images.mkdir(parents=True, exist_ok=True)
    thermal.mkdir(parents=True, exist_ok=True)
    clahe = cv2.createCLAHE(clipLimit=3.0, tileGridSize=(8, 8))
    if args.lens is None:
        args.lens = 'thermal'
    frames = []
    tmin, tmax = [], []
    # drop blank frames and frames whose radiometry has drifted (the whole scene offset by tens of
    # degrees, e.g. before a camera recalibrates), judged by the median scene temperature
    if not level_hotspot:
        blank, medians, typical = frame_medians(args.mkv, selected)
    else:
        blank.intersection_update(selected)
        medians = {i: medians[i] for i in selected if i in medians}
        if not medians:
            fatal('no selected frames pass the temperature filters')
        typical = float(np.median(list(medians.values())))
    drifted = sorted(i for i, m in medians.items() if abs(m - typical) > args.max_median_dev)
    keep = set(medians) - set(drifted)
    if not keep:
        fatal('no selected frames pass the temperature filters')
    shifts = level_shifts({i: medians[i] for i in keep}, typical) if args.level else {}
    for i, meta, raw in decode_frames(args.mkv, keep):
        raw = rotate(raw, rotation)
        shift = shifts.get(i, 0.0)
        celsius = raw_to_celsius(raw, meta) + shift
        name = '%05d.png' % i
        cv2.imwrite(str(images / name), feature_image(celsius, clahe))
        cv2.imwrite(str(thermal / name), raw)
        centre, R = frame_pose(meta, local)
        tmin.append(float(np.percentile(celsius, 1)))
        tmax.append(float(celsius.max()))
        provenance = thermal_provenance(meta)
        frames.append(dict(provenance=provenance, index=i, name=name, utc_us=meta['telemetry'].get('utc_us'),
                           position=centre.tolist(), rotation=R.tolist(),
                           minimum_c=float(celsius.min()), maximum_c=float(celsius.max()),
                           temperature_scale_k=meta.get('temperature_scale_k', 1 / 64),
                           temperature_offset_k=meta.get('temperature_offset_k', 0) + shift))
        if args.level:
            frames[-1]['level_shift_c'] = shift
    # a calibrated camera's hfov_deg is the corrected one
    optics = extraction_optics(args, args.hfov or (first.get('optics') or {}).get('nominal_hfov_deg')
                               or first.get('hfov_deg'))
    info = dict(**optics, source=str(args.mkv.resolve()), width=width, height=height, hfov_deg=hfov,
                K=K.tolist(), rotation_deg=rotation,
                origin=dict(lat=t_lat, lon=t_lon, alt_amsl=home_alt, frame='ENU, up from takeoff altitude'),
                target_enu=[0.0, 0.0, target_up],
                temperature_c=dict(p1=float(np.median(tmin)), max=float(np.max(tmax))),
                frames=frames)
    if args.level:
        info['levelled_to_median_c'] = typical
    (args.workdir / 'frames.json').write_text(json.dumps(info, indent=1))
    if blank:
        print('skipped %d blank frames: %s' % (len(blank), ', '.join(map(str, sorted(blank)))))
    if drifted:
        print('skipped %d frames with median temperature more than %.0f C from the typical %.1f C: %s' % (
            len(drifted), args.max_median_dev, typical, ', '.join(map(str, drifted))))
    if shifts:
        s = list(shifts.values())
        print('levelled to a median of %.1f C: shifts %.1f to %.1f C' % (typical, min(s), max(s)))
    print('wrote %d frames to %s' % (len(frames), args.workdir))


if __name__ == '__main__':
    main()
