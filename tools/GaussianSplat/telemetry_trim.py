#!/usr/bin/env python3
"""Estimate optical calibration from SfM work directories and score frozen fits on held-out frames.

For legacy data, --provenance takes JSON keyed by work directory basename. Each value
contains extraction optics and a frames object keyed by image name with UTC, measured_angles,
source, ages and klv_offset_ms. Optional group and segment labels select manoeuvres and laps.
Unlabelled frames use contiguous 20-second blocks. --assume-raw declares legacy telemetry raw.
"""

import argparse
from bisect import bisect_left
from collections import Counter
from dataclasses import dataclass
from datetime import datetime, timezone
from itertools import groupby
import json
import math
from pathlib import Path
import tempfile
import zlib

import numpy as np
from scipy.optimize import least_squares
from scipy.spatial.transform import Rotation

from splat_common import (
    app_rotation,
    camera_rotation,
    frame_provenance,
    import_pycolmap,
    read_mkv_metadata,
    thermal_provenance,
    trim_in_app_basis,
    trim_in_camera_basis,
)

AXES = ('roll', 'tilt', 'pan')
METHODS = ('identity', 'tilt_only', 'full_trim', 'focal_only', 'combined')
RAYS = {'centre': slice(0, 1), 'mid_edge': slice(1, 5), 'corners': slice(5, 9)}


def lens_id(lens, trim, scale):
    """CRC32 of the compact JSON tuple; quantize nearest with halves away from zero."""
    def quantize(value):
        return int(math.copysign(math.floor(abs(value) + 0.5), value))

    values = [lens, *(quantize(trim[k] * 100) for k in AXES), quantize(scale * 10000)]
    return (zlib.crc32(json.dumps(values, separators=(',', ':')).encode()) & 0x7fffffff) or 1


def trim_dict(radians):
    return dict(zip(AXES, np.degrees(trim_in_app_basis(radians)).tolist()))


def robust_mean(errors, weights):
    """Huber location on SO(3), with a one-degree angular transition."""
    current = errors.mean(weights=weights)
    for _ in range(40):
        logs = (current.inv() * errors).as_rotvec()
        huber = np.minimum(1, np.radians(1) / np.maximum(np.linalg.norm(logs, axis=1), 1e-15))
        step = np.average(logs, axis=0, weights=weights * huber)
        current = current * Rotation.from_rotvec(step)
        if np.linalg.norm(step) < 1e-10:
            break
    return current


def fit_rotations(errors, segments):
    names, membership, counts = np.unique(segments, return_inverse=True, return_counts=True)
    weights = 1.0 / counts[membership]
    trim = robust_mean(errors, weights)
    rng = np.random.default_rng(2026)
    # Identical block multiplicities give identical fits.
    draws = rng.multinomial(len(names), np.full(len(names), 1 / len(names)), size=600)
    unique, repeats = np.unique(draws, axis=0, return_counts=True)
    samples = [robust_mean(errors, weights * d[membership]).as_rotvec() for d in unique]
    ci = np.percentile(
        np.repeat(np.degrees(trim_in_app_basis(samples)), repeats, axis=0), [2.5, 97.5], axis=0
    )
    return trim, dict(zip(AXES, ci.T.tolist()))


def image_points(w, h):
    x, y = w / 2, h / 2
    return np.array(
        [
            [x, y],
            [0.0, y],
            [w, y],
            [x, 0.0],
            [x, h],
            [0.0, 0.0],
            [w, 0.0],
            [w, h],
            [0.0, h],
        ]
    )


def unproject(camera, pixels):
    uv = camera.cam_from_img(pixels)
    rays = np.column_stack((uv, np.ones(len(pixels))))
    if not np.isfinite(rays).all() or not np.allclose(camera.img_from_cam(rays), pixels, atol=1e-4, rtol=0):
        raise ValueError('camera model cannot invert the active image')
    return rays


def focal_report(camera, nominal):
    w, h = camera.width, camera.height
    centre = np.array([w, h]) / 2
    pixels = image_points(w, h)
    rays = unproject(camera, pixels)
    a, b = rays[1:3]
    angle = math.atan2(np.linalg.norm(np.cross(a, b)), a @ b)
    f0 = w / (2 * math.tan(math.radians(nominal) / 2))
    edge = math.tan(math.radians(nominal) / 2) / math.tan(angle / 2)
    grid = np.stack(
        np.meshgrid(np.linspace(0.5, w - 0.5, 101), np.linspace(0.5, h - 0.5, 101)), axis=-1
    ).reshape(-1, 2)
    uv = unproject(camera, grid)[:, :2]
    interior = np.sum(uv * (grid - centre)) / np.sum(uv**2) / f0
    residual = {}
    for label, scale in [('edge', edge), ('interior', interior)]:
        e = np.linalg.norm(centre + f0 * scale * rays[:, :2] - pixels, axis=1)
        residual[label] = dict(mid_edge=float(max(e[1:5])), corner=float(max(e[5:])))
    return dict(
        edge_scale=edge, interior_scale=interior, hfov_true_deg=math.degrees(angle), residual_px=residual
    )


@dataclass
class Work:
    name: str
    optics: dict
    model: dict
    focal: dict
    ground: float
    camera: object
    frames: list
    rejected: Counter


def recover_recording(recording, directories, supplement):
    """Verify legacy frame identity and recover metadata from original packets, without decoding images."""
    from extract_ts_frames import camera_rotation as klv_rotation, recording_telemetry

    wanted = {}
    for path in directories:
        rows = supplement.setdefault(path.name, {}).setdefault('frames', {})
        for f in json.loads((path / 'frames.json').read_text())['frames']:
            wanted.setdefault(f['utc_us'], []).append((f, rows))
    found = set()

    def attach(f, rows, stamp, rotation, provenance, offset):
        stored = f.get('provenance') or {}
        if provenance.get('optics_state') == 'raw' and stored.get('optics_state') == 'applied':
            # apply_trim corrected the extracted pose after recording.
            cd = stored.get('applied_trim_cd')
            if not isinstance(cd, list) or len(cd) != 3:
                raise ValueError(f"{f['name']}: missing applied trim")
            if rotation is not None:
                trim = trim_in_camera_basis(np.radians(np.array(cd) / 100.0))
                rotation = rotation @ Rotation.from_rotvec(trim).as_matrix()
            provenance = dict(provenance, optics_state='applied')
        if f.get('rotation') is not None and (
            rotation is None or not np.allclose(rotation, f['rotation'], atol=1e-6, rtol=0)
        ):
            raise ValueError(f"{f['name']}: recording disagrees with prior orientation")
        values = dict(provenance, utc_us=stamp)
        if offset is not None:
            values['klv_offset_ms'] = 1000 * (offset - f['media_s'])
        row = rows.setdefault(f['name'], {})
        row.update(values)
        found.add(stamp)

    if recording.suffix.lower() == '.mkv':
        for index, _, meta in read_mkv_metadata(recording):
            snap = meta.get('telemetry') or {}
            stamp = snap.get('utc_us')
            if stamp not in wanted:
                continue
            if any(f['index'] != index for f, _ in wanted[stamp]):
                raise ValueError('thermal packet index disagrees with work directory')
            provenance = thermal_provenance(meta)
            rotation = camera_rotation(snap) if snap.get('vehicle_attitude') else None
            for f, rows in wanted[stamp]:
                attach(f, rows, stamp, rotation, provenance, None)
    else:
        import av

        with av.open(str(recording)) as container:
            video = container.streams.video[0]
            origin = float((video.start_time or 0) * video.time_base)
            klv, sei = recording_telemetry(container)
        stamps = sorted(sei)

        def image_sei(media_s):
            # SEI is keyed by the image's own video PTS, not by its KLV packet
            i = bisect_left(stamps, media_s + origin - 1e-6)
            return sei[stamps[i]] if i < len(stamps) and stamps[i] - (media_s + origin) < 1e-6 else None

        for pts, k in klv.items():
            if k['utc_us'] not in wanted:
                continue
            for frame, rows in wanted[k['utc_us']]:
                provenance = dict(image_sei(frame['media_s']) or frame_provenance(None, 'klv'))
                provenance.update(measured_angles=k['measured_angles'], heading_deg=k.get('yaw'))
                if provenance.get('nominal_hfov_deg') is None:
                    provenance['nominal_hfov_deg'] = k.get('hfov')  # KLV's is corrected once applied
                attach(frame, rows, k['utc_us'], klv_rotation(k), provenance, pts - origin)
    if set(wanted) != found:
        raise ValueError(f'{recording.name}: missing {len(set(wanted)-found)} original frame timestamps')


def label_segments(frames, site):
    """Use supplied lap labels, or count revolutions within explicitly identified CIRCLE runs."""
    for run, (group, rows) in enumerate(groupby(frames, key=lambda f: f.get('group')), 1):
        rows = list(rows)
        start = rows[0]['utc']
        if group == 'CIRCLE' and len(rows) >= 3 and all(not f.get('segment') for f in rows):
            xy = np.array([f['pos'][:2] for f in rows])
            centre = xy.mean(axis=0)
            fit = least_squares(
                lambda q: np.linalg.norm(xy - q[:2], axis=1) - q[2],
                [*centre, np.linalg.norm(xy - centre, axis=1).mean()],
                loss='soft_l1',
            )
            delta = xy - fit.x[:2]
            phase = np.unwrap(np.arctan2(delta[:, 0], delta[:, 1]))
            travel = phase - phase[0]
            if np.ptp(travel) >= np.pi / 2:
                sense = np.sign(travel[-1])
                for f, angle in zip(rows, travel):
                    f['turn_direction'] = 'clockwise' if sense > 0 else 'anticlockwise'
                    f['segment'] = f'run {run} lap {1+int(max(0.,sense*angle)/(2*np.pi))}'
        for f in rows:
            block = int((f['utc'] - start) // 20)
            f['segment'] = site + ' ' + str(f.get('segment') or f'run {run} block {block}')


def load_work(path, supplement, args):
    source = json.loads((path / 'frames.json').read_text())
    sparse = path / 'colmap/sparse/final'
    if source.get('pose_source') == 'transferred' or (sparse / 'transfer.json').exists():
        raise ValueError(f'{path.name}: transferred poses')
    extra = supplement.get(path.name, {})
    optics = {}
    for key, override in [
        ('camera_model', args.camera_model),
        ('lens', args.lens),
        ('fitted_zoom', args.optical_zoom),
        ('digital_zoom', args.digital_zoom),
        ('nominal_hfov_deg', args.nominal_hfov),
        ('flight_id', args.flight_id),
    ]:
        values = [v for v in (source.get(key), extra.get(key), override) if v is not None]
        if len(set(values)) > 1:
            raise ValueError(f'{path.name}: conflicting {key}')
        optics[key] = next(iter(values), None)
    if optics['nominal_hfov_deg'] is None and 'nominal_hfov_deg' not in source:
        optics['nominal_hfov_deg'] = source.get('hfov_deg')
    if not all(
        optics[k] for k in ('camera_model', 'lens', 'fitted_zoom', 'digital_zoom', 'nominal_hfov_deg')
    ):
        raise ValueError(f'{path.name}: specify lens, camera model, nominal HFOV and optical/digital zoom')
    if optics['lens'] not in ('wide', 'zoom', 'thermal') or not 0 < optics['nominal_hfov_deg'] < 180:
        raise ValueError('invalid lens or nominal HFOV')
    if any(not math.isfinite(optics[k]) or optics[k] < 1 for k in ('fitted_zoom', 'digital_zoom')):
        raise ValueError('invalid zoom')
    rec = import_pycolmap().Reconstruction(str(sparse))
    if rec.num_cameras() != 1:
        raise ValueError(f'{path.name}: expected one physical lens and zoom per work directory')
    (cam,) = rec.cameras.values()
    if (cam.width, cam.height) != (source['width'], source['height']):
        raise ValueError('model dimensions disagree with extracted images')
    optics['image'] = dict(width=cam.width, height=cam.height, rotation_deg=source.get('rotation_deg', 0))
    model = dict(name=cam.model.name, params=cam.params.tolist())
    focal = focal_report(cam, optics['nominal_hfov_deg'])
    if rec.num_points3D() == 0:
        raise ValueError(f'{path.name}: empty reconstruction')
    xyz = np.array([pt.xyz for pt in rec.points3D.values()])
    near = np.linalg.norm(xyz[:, :2] - np.median(xyz[:, :2], axis=0), axis=1) < 150
    if not near.any():
        raise ValueError(f'{path.name}: no nearby points for ground plane')
    ground = float(np.percentile(xyz[near, 2], 20))
    images = {im.name: im for im in rec.images.values() if im.has_pose}
    frames, rejected = [], Counter()
    seen = set()
    for f in source['frames']:
        name = f['name']
        if name in seen:
            raise ValueError(f'duplicate image {name}')
        seen.add(name)
        p = dict(f.get('provenance', {}))
        legacy = extra.get('frames', {}).get(name, {})
        if legacy and legacy.get('utc_us') != f.get('utc_us'):
            raise ValueError(f'{name}: provenance UTC mismatch')
        if any(key in p and p[key] is not None and p[key] != value for key, value in legacy.items()):
            raise ValueError(f'{name}: supplemental provenance conflicts with recorded metadata')
        p.update(legacy)
        if p.get('lens') and p['lens'] != optics['lens']:
            raise ValueError(f'{name}: mixed lenses')
        nominal = p.get('nominal_hfov_deg')
        if nominal is not None and abs(nominal - optics['nominal_hfov_deg']) > 0.02:
            raise ValueError(f'{name}: changing nominal HFOV')
        undo = None
        if p.get('optics_state') == 'applied':
            # The camera reported R_raw * exp(applied). Taking that trim off again makes the
            # fit the total trim, whatever was loaded when each frame was recorded.
            cd = p.get('applied_trim_cd')
            if not (isinstance(cd, list) and len(cd) == 3 and
                    all(isinstance(v, (int, float)) and np.isfinite(v) for v in cd)):
                raise ValueError(f'{name}: corrected input cannot provide a total trim')
            undo = Rotation.from_rotvec(trim_in_camera_basis(np.radians(np.array(cd) / 100.0))).inv()
            p['optics_state'] = 'raw'
            p['applied'] = [int(v) for v in cd] + [p.get('applied_cal_id')]
        if p.get('optics_state') != 'raw' and not args.assume_raw:
            raise ValueError(
                f'{name}: unknown calibration state (use --assume-raw for verified legacy input)'
            )
        im = images.get(name)
        if im is None or im.num_points3D < 500:
            rejected['unregistered or fewer than 500 observations'] += 1
            continue
        if p.get('measured_angles') is not True or not f.get('utc_us') or f.get('rotation') is None:
            rejected['missing measured pose or time'] += 1
            continue
        offset = p.get('klv_offset_ms')
        if p.get('source') == 'klv' and (offset is None or not abs(offset) <= 100 + 1e-7):
            rejected['KLV association exceeds 100 ms or unknown'] += 1
            continue
        # Six occupied cells are sufficient; no need to visit all remaining observations.
        cells = set()
        for pt in im.get_observation_points2D():
            x, y = pt.xy
            if 0 <= x < cam.width and 0 <= y < cam.height:
                cells.add((int(3 * x / cam.width), int(3 * y / cam.height)))
            if len(cells) >= 6:
                break
        if len(cells) < 6:
            rejected['observations in fewer than six cells'] += 1
            continue
        r = np.asarray(f['rotation'])
        if not np.allclose(r.T @ r, np.eye(3), atol=1e-6) or np.linalg.det(r) < 0:
            raise ValueError(f'{name}: invalid telemetry rotation')
        if undo is not None:
            r = r @ undo.as_matrix()
        if not np.isfinite(f['position']).all() or not np.isfinite(f['utc_us']):
            rejected['invalid telemetry position or time'] += 1
            continue
        frames.append(
            dict(
                p,
                utc=f['utc_us'] * 1e-6,
                tel=r,
                sfm=im.cam_from_world().rotation.matrix().T,
                pos=np.array(f['position']),
                centre=im.projection_center(),
                site=path.name,
            )
        )
    frames.sort(key=lambda f: f['utc'])
    if not frames:
        raise ValueError(f'{path.name}: no eligible frames: {dict(rejected)}')
    label_segments(frames, path.name)
    return Work(path.name, optics, model, focal, ground, cam, frames, rejected)


def rotations(frames):
    tel = np.array([f['tel'] for f in frames])
    sfm = np.array([f['sfm'] for f in frames])
    return Rotation.from_matrix(tel.transpose(0, 2, 1) @ sfm)


def rms(errors):
    return float(np.degrees(np.sqrt(np.mean(errors.magnitude() ** 2))))


def summarize(v):
    n = np.linalg.norm(v, axis=1)
    if not len(n):
        return dict(count=0, signed_mean=None, median=None, p90=None)
    return dict(
        count=len(n),
        signed_mean=v.mean(axis=0).tolist(),
        median=float(np.median(n)),
        p90=float(np.percentile(n, 90)),
    )


def score_rays(work, frames, trim, scale):
    """Hit the same model plane from both poses. Reproject the candidate hit in the SfM image."""
    w, h = work.camera.width, work.camera.height
    pixels = image_points(w, h)
    ref = unproject(work.camera, pixels)
    f0 = w / (2 * math.tan(math.radians(work.optics['nominal_hfov_deg']) / 2))
    frd = trim_in_app_basis(trim.as_rotvec())
    tilt = Rotation.from_rotvec(trim_in_camera_basis([0, frd[1], 0])).as_matrix()
    tel, sfm, pos, centre = (np.array([f[k] for f in frames]) for k in ('tel', 'sfm', 'pos', 'centre'))

    def hits(r, c, rays):
        direction = np.einsum('nij,kj->nki', r, rays)
        with np.errstate(divide='ignore', invalid='ignore'):
            t = (work.ground - c[:, None, 2]) / direction[:, :, 2]
            points = c[:, None, :] + direction * t[:, :, None]
        return points, (direction[:, :, 2] < -0.02 * np.linalg.norm(direction, axis=2)) & (t > 0)

    truth, valid = hits(sfm, centre, ref)
    results = {}
    for method in METHODS:
        rotation = tel
        if method == 'tilt_only':
            rotation = tel @ tilt
        elif method in ('full_trim', 'combined'):
            rotation = tel @ trim.as_matrix()
        focal = f0 * (scale if method in ('focal_only', 'combined') else 1)
        rays = np.column_stack(((pixels - [w / 2, h / 2]) / focal, np.ones(9)))
        points, mask = hits(rotation, pos, rays)
        camera_xyz = np.einsum('nji,nkj->nki', sfm, points - centre[:, None, :])
        usable = mask & (camera_xyz[:, :, 2] > 0)
        uv = np.full(points.shape[:2] + (2,), np.nan)
        if np.any(usable):
            uv[usable] = work.camera.img_from_cam(camera_xyz[usable])
        valid &= usable & np.isfinite(uv).all(axis=2)
        results[method] = ((points - truth)[:, :, :2], uv - pixels)
    return results, valid


def validation(works, selected, trim, scale):
    chunks = {m: [] for m in METHODS}
    groups, manoeuvres, sites, errors = [], [], [], []
    for work in works:
        fs = selected[work.name]
        if not fs:
            continue
        result, valid = score_rays(work, fs, trim, scale)
        for method in METHODS:
            ground, pixels = result[method]
            chunks[method].append(np.stack([ground, pixels], axis=2))
        groups.extend(f['segment'] for f in fs)
        sites.extend([work.name] * len(fs))
        manoeuvres.extend(f.get('group', 'unlabelled') for f in fs)
        errors.extend(rotations(fs).as_quat())
        for method in METHODS:
            chunks[method][-1][~valid] = np.nan
    if not groups:
        return None
    groups = np.array(groups)
    err = Rotation.from_quat(np.array(errors))
    frd = trim_in_app_basis(trim.as_rotvec())
    tilt = Rotation.from_rotvec(trim_in_camera_basis([0, frd[1], 0]))
    subsets = {'all': np.ones(len(groups), dtype=bool)}
    for prefix, labels in [('', groups), ('site ', sites), ('group ', manoeuvres)]:
        array = np.array(labels)
        for label in np.unique(array):
            subsets[prefix + label] = array == label
    blocks = {}
    for method, pieces in chunks.items():
        values = np.concatenate(pieces)
        for label, mask in subsets.items():
            v = values[mask]
            row = blocks.setdefault(label, {}).setdefault(method, {})
            angle = err[mask]
            if method == 'tilt_only':
                angle = tilt.inv() * angle
            elif method in ('full_trim', 'combined'):
                angle = trim.inv() * angle
            row['rotation_deg'] = summarize(np.degrees(trim_in_app_basis(angle.as_rotvec())))
            row['rotation_deg']['rms'] = rms(angle)
            for region, indices in RAYS.items():
                sample = v[:, indices].reshape(-1, 2, 2)
                sample = sample[np.isfinite(sample).all(axis=(1, 2))]
                row[region] = dict(ground_m=summarize(sample[:, 0]), pixels=summarize(sample[:, 1]))
    out = dict(
        inputs=[w.name for w in works if selected[w.name]],
        frames=len(groups),
        rotation_rms_deg=dict(before=rms(err), after=rms(trim.inv() * err)),
        by_segment=blocks,
    )
    for metric in ('ground_m', 'pixels'):
        out[metric] = {
            key: dict(
                before=blocks['all']['identity'][key][metric], after=blocks['all']['combined'][key][metric]
            )
            for key in RAYS
        }
    return out


def diagnostics(frames, trim):
    differences = rotations(frames)
    segments = np.array([f['segment'] for f in frames])
    sites = np.array([f['site'] for f in frames])
    headings = np.array(
        [f.get('heading_deg') if f.get('heading_deg') is not None else np.nan for f in frames]
    )

    def by_label(labels):
        rows = []
        for label in np.unique(labels):
            ix = labels == label
            _, membership, counts = np.unique(segments[ix], return_inverse=True, return_counts=True)
            fit = robust_mean(differences[ix], 1.0/counts[membership])
            rows.append(
                dict(
                    name=str(label),
                    frames=int(ix.sum()),
                    trim_deg=trim_dict(fit.as_rotvec()),
                    rotation_rms_deg=dict(
                        before=rms(differences[ix]), after=rms(trim.inv() * differences[ix])
                    ),
                )
            )
        return rows

    velocity, residual, down = [], [], []
    for a, b, c in zip(frames, frames[1:], frames[2:]):
        dt = c['utc'] - a['utc']
        if a['segment'] != b['segment'] or b['segment'] != c['segment'] or not 0 < dt < 1.5:
            continue
        velocity.append(Rotation.from_matrix(a['tel'].T @ c['tel']).as_rotvec() / dt)
        residual.append(Rotation.from_matrix(b['tel'].T @ b['sfm']).as_rotvec())
        down.append(-b['tel'][2])
    timing = {}
    for key in ('vehicle_age_ms', 'gimbal_age_ms', 'position_age_ms', 'klv_offset_ms'):
        vals = [abs(f[key]) for f in frames if f.get(key) is not None]
        timing[key + '_p95'] = float(np.percentile(vals, 95)) if vals else None
    timing['latency_fit_ms'] = None
    if velocity:
        design = np.column_stack([np.tile(np.eye(3), (len(velocity), 1)), np.ravel(down), np.ravel(velocity)])
        coef, _, rank, _ = np.linalg.lstsq(design, np.ravel(residual), rcond=1e-8)
        if rank == 5:
            timing['latency_fit_ms'] = float(1000 * coef[-1])
    dp = np.array([f['centre'] - f['pos'] for f in frames])
    bins = [
        f'{int(h%360)//45*45:03d}-{int(h%360)//45*45+45:03d}' if np.isfinite(h) else 'unknown'
        for h in headings
    ]
    return dict(
        segments=by_label(segments),
        sites=by_label(sites),
        heading_bins=by_label(np.array(bins)),
        timing=timing,
        position_m=dict(
            sfm_minus_telemetry_std=dp.std(axis=0).tolist(), sfm_minus_telemetry_mean=dp.mean(axis=0).tolist()
        ),
        rotation_rms_deg=dict(before=rms(differences), after=rms(trim.inv() * differences)),
    )


def select(works, groups):
    return {w.name: [f for f in w.frames if not groups or f.get('group') in groups] for w in works}


def estimate(fit, test, extra, args):
    # The representative model describes one real fit; retain all contributing models below.
    first = fit[0]
    for work in [*fit, *test, *extra]:
        for key in ('camera_model', 'lens', 'fitted_zoom', 'digital_zoom', 'image', 'nominal_hfov_deg'):
            if work.optics[key] != first.optics[key]:
                raise ValueError(f'{work.name}: incompatible {key}')
    selected = select(fit, args.fit_group)
    if not all(selected.values()):
        raise ValueError('no selected fit frames in an input')
    fs = [f for subset in selected.values() for f in subset]
    segments = [f['segment'] for f in fs]
    trim, ci = fit_rotations(rotations(fs), segments)
    counts = [len(set(f['segment'] for f in selected[w.name])) for w in fit]
    focal = {**first.focal, 'residual_px': dict(first.focal['residual_px'])}
    for key in ('edge_scale', 'interior_scale'):
        focal[key] = float(np.average([w.focal[key] for w in fit], weights=counts))
    if len(fit) > 1:
        focal['hfov_true_deg'] = math.degrees(
            2 * math.atan(math.tan(math.radians(first.optics['nominal_hfov_deg']) / 2) / focal['edge_scale'])
        )
        for label in ('edge', 'interior'):
            # Worst mid-edge and corner residual across the fitted models at the exported scale.
            residuals = []
            for w in fit:
                cam = w.camera
                px = image_points(cam.width, cam.height)
                nominal_f = cam.width / (2 * math.tan(math.radians(w.optics['nominal_hfov_deg']) / 2))
                diff = unproject(cam, px)[:, :2] * nominal_f * focal[label + '_scale'] + px[0] - px
                residuals.append(np.linalg.norm(diff, axis=1))
            worst = np.max(residuals, axis=0)
            focal['residual_px'][label] = dict(mid_edge=float(max(worst[1:5])), corner=float(max(worst[5:])))
        focal['by_input'] = {w.name: dict(model=w.model, **w.focal) for w in fit}
    values = trim_dict(trim.as_rotvec())
    evidence = diagnostics(fs, trim)

    def identity(w, f):
        return (w.optics['flight_id'], f['utc'])

    used = {identity(w, f) for w in fit for f in selected[w.name]}
    if len(used) != len(fs):
        raise ValueError('overlapping fit observations')
    for label, works, groups in [
        ('holdout', test, args.test_group),
        ('additional_holdout', extra, args.extra_group),
    ]:
        split = select(works, groups)
        keys = [identity(w, f) for w in works for f in split[w.name]]
        if any(k in used for k in keys) or len(set(keys)) != len(keys):
            raise ValueError(f'{label} overlaps another split')
        used.update(keys)
        result = validation(works, split, trim, focal['edge_scale'])
        if works and not result:
            raise ValueError(f'no selected {label} frames')
        if result or label == 'holdout':
            evidence[label] = result
    evidence.update(
        fit=dict(
            inputs=[w.name for w in fit],
            frames=len(fs),
            segments=len(set(segments)),
            rejected=sum(sum(w.rejected.values()) + len(w.frames) for w in fit) - len(fs),
        ),
        flight_ids=sorted({w.optics['flight_id'] for w in fit if w.optics['flight_id']}),
        legacy_raw_asserted=any(f.get('optics_state') != 'raw' for f in fs),
        # calibrations the camera had applied in the fitted frames, already included in the trim
        includes_applied=[
            dict(trim_cd=list(a[:3]), cal_id=a[3])
            for a in sorted({tuple(f['applied']) for f in fs if f.get('applied')}, key=str)
        ],
        trim_ci_deg=ci,
        focal=focal,
        truth='sfm, no surveyed control',
        ground_plane_enu_m={w.name: w.ground for w in [*fit, *test, *extra]},
        rejected_by_input={w.name: dict(w.rejected) for w in [*fit, *test, *extra]},
    )
    reasons = []
    if any(not w.optics['flight_id'] for w in fit):
        reasons.append('flight identity unknown')
    elif len({w.optics['flight_id'] for w in fit}) == 1:
        reasons.append('single flight')
    turns = {f.get('turn_direction') for f in fs} - {None}
    if len(turns) < 2:
        reasons.append('one turn direction' if turns else 'turn direction unknown')
    # one reconstruction's intrinsics cover every image in its work directory
    shared = sorted({w.name for w in fit} & {w.name for w in [*test, *extra]})
    evidence['focal_holdout_independent'] = not shared
    if shared:
        reasons.append('focal scale fitted with the held-out images (shared work directory)')
    holdout = evidence['holdout']
    if not holdout:
        reasons.append('no held-out input')
    elif (
        holdout['rotation_rms_deg']['before'] < 1e-10
        or holdout['rotation_rms_deg']['after'] > 0.75 * holdout['rotation_rms_deg']['before']
    ):
        reasons.append('held-out rotation RMS improved by less than 25%')
    for k, (lo, hi) in ci.items():
        if hi - lo > 0.5 or (lo <= 0 <= hi and abs(values[k]) > 0.3):
            reasons.append(f'{k} poorly constrained')
    if len(set(segments)) < 3 or len(fs) < 200:
        reasons.append('fewer than three segments or 200 frames')
    app = app_rotation(np.array([f['tel'] for f in fs]))
    pitch = np.degrees(np.arctan2(-app[:, 2, 0], np.hypot(app[:, 0, 0], app[:, 1, 0])))
    evidence['pitch_range_deg'] = [float(pitch.min()), float(pitch.max())]
    if np.ptp(pitch) < 10:
        reasons.append('camera pitch range under 10 degrees')
    if first.optics['lens'] == 'zoom':
        reasons.append(f"zoom lens fitted at {first.optics['fitted_zoom']}x only")
    if abs(focal['interior_scale'] / focal['edge_scale'] - 1) > 0.005:
        reasons.append('edge and interior focal scales differ by more than 0.5%')
    # the camera's CAL_* limits; the importers reject anything outside them
    if any(abs(v) > 10 for v in values.values()):
        reasons.append('trim outside +/-10 degrees')
    if not 0.9 <= focal['edge_scale'] <= 1.1:
        reasons.append('focal scale outside 0.9-1.1')
    return dict(
        id=lens_id(first.optics['lens'], values, focal['edge_scale']),
        status='caution' if reasons else 'ok',
        reasons=reasons,
        trim_deg=values,
        focal_scale=focal['edge_scale'],
        model=first.model,
        evidence=evidence,
        **{k: first.optics[k] for k in ('nominal_hfov_deg', 'fitted_zoom', 'digital_zoom', 'image')},
    )


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = p.add_mutually_exclusive_group(required=True)
    mode.add_argument('--report', nargs='+', type=Path, help='print diagnostics without writing a file')
    mode.add_argument('--fit', nargs='+', type=Path)
    p.add_argument('--test', nargs='+', type=Path, default=[])
    p.add_argument('--extra-test', nargs='+', type=Path, default=[], help='second disjoint validation set')
    for split in ('fit', 'test', 'extra'):
        p.add_argument(f'--{split}-group', nargs='+', help='include only these frame group labels')
    p.add_argument(
        '--recording',
        action='append',
        default=[],
        metavar='WORKNAME=FILE',
        help='recover missing frame provenance from the original TS or thermal MKV; repeat per work',
    )
    p.add_argument('--provenance', type=Path, help='per-input legacy provenance JSON')
    p.add_argument('--assume-raw', action='store_true')
    p.add_argument('--flight-id')
    p.add_argument('--camera-model')
    p.add_argument('--camera-id')
    p.add_argument('--lens', choices=('wide', 'zoom', 'thermal'))
    p.add_argument('--optical-zoom', type=float)
    p.add_argument('--digital-zoom', type=float)
    p.add_argument('--nominal-hfov', type=float)
    p.add_argument('--strict', action='store_true')
    p.add_argument('--out', type=Path)
    args = p.parse_args(argv)
    if bool(args.report) == bool(args.out):
        p.error('--fit requires --out; --report writes only to stdout')
    paths = args.fit or args.report
    try:
        supplement = json.loads(args.provenance.read_text()) if args.provenance else {}
        inputs = list(dict.fromkeys(paths + args.test + args.extra_test))
        originals = {}
        for item in args.recording:
            name, sep, filename = item.partition('=')
            matches = [path for path in inputs if path.name == name]
            if not sep or len(matches) != 1:
                raise ValueError('--recording requires one input directory basename and a file')
            originals.setdefault(Path(filename), []).extend(matches)
        for recording, directories in originals.items():
            recover_recording(recording, directories, supplement)
        all_works = {path: load_work(path, supplement, args) for path in inputs}
        if len(all_works) != len({w.name for w in all_works.values()}):
            raise ValueError('work directory names must be distinct')
        models = {w.optics['camera_model'] for w in all_works.values()}
        if len(models) != 1:
            raise ValueError('mixed camera models')
        lenses = {}
        for lens in sorted({w.optics['lens'] for w in all_works.values()}):
            fit, test, extra = (
                [all_works[path] for path in split if all_works[path].optics['lens'] == lens]
                for split in (paths, args.test, args.extra_test)
            )
            if not fit:
                raise ValueError(f'{lens}: no fit input')
            lenses[lens] = estimate(fit, test, extra, args)
        canonical = json.dumps(lenses, sort_keys=True, separators=(',', ':'), allow_nan=False).encode()
        calibration = dict(
            schema='apcg.calibration.v1',
            id=zlib.crc32(canonical),
            created_utc=datetime.now(timezone.utc).isoformat(timespec='seconds').replace('+00:00', 'Z'),
            tool=dict(name='telemetry_trim.py', version='1'),
            camera_model=models.pop(),
            camera_id=args.camera_id,
            semantics='total',
            axes='forward-right-down; R_true = R_reported * exp([roll,tilt,pan]); hfov spans full active image edges',
            lenses=lenses,
        )
        output = json.dumps(calibration, indent=2, allow_nan=False) + '\n'
        if args.report:
            print(output, end='')
        if args.strict and any(result['status'] == 'caution' for result in lenses.values()):
            messages = [f"{name}: {', '.join(result['reasons'])}" for name, result in lenses.items()]
            p.exit(1, 'caution: ' + '; '.join(messages) + '\n')
        if args.out:
            with tempfile.NamedTemporaryFile(mode='w', dir=args.out.parent, delete=False) as tmp:
                temp_path = Path(tmp.name)
                try:
                    tmp.write(output)
                    tmp.close()
                    temp_path.replace(args.out)
                finally:
                    temp_path.unlink(missing_ok=True)
    except (ValueError, RuntimeError, OSError, ImportError) as exc:
        p.exit(2, f'{p.prog}: {exc}\n')


if __name__ == '__main__':
    main()
