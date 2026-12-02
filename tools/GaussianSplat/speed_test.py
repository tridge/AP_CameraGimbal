#!/usr/bin/env python3
"""Time ways of making a thermal splat and build a page that compares the results.

    speed_test.py PLAN.json OUT [--only NAME ...]

PLAN.json:

    {"title": "Orbit timings",
     "calibration": "calibration.json",
     "data": {"a": {"mkv": "orbit.mkv", "lat": -35.0, "lon": 149.0, "label": "Orbit A"}},
     "variants": [
       {"name": "a-base", "data": "a", "desc": "Baseline", "sfm": "--thresholds 16,4"},
       {"name": "a-fast", "data": "a", "desc": "One round from trimmed poses", "step": 3,
        "trim": true, "sfm": "--thresholds 8 --max-features 4096", "train": "--iterations 15000"}]}

Paths are relative to the plan. A variant runs extract_frames.py (--step, default 2, and
"extract" arguments), sfm.py --mapper prior, then train.py, one at a time so that the times
compare. Each timed SfM run uses its own COLMAP directory, so "sfm" cannot set --colmap-dir.
Training uses that reconstruction and its own output, so "train" cannot set --sparse or --out.
"trim" applies the calibration file to the telemetry poses first, as a camera with
it loaded would have recorded them (apply_trim.py). A finished variant is skipped on a rerun
unless its settings, recording, calibration or pipeline code changed, and is left off the
page until it has been run again. The exit status is 1 if any failed.

OUT/site is the page: serve it over http and open index.html. It shows two variants side by
side with their views, colormap and temperature range linked. With the automatic range each
side still scales to its own picture: set a fixed range to compare temperatures by colour.
"""
import argparse
import hashlib
import json
import math
import re
import shlex
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import apply_trim  # noqa: E402

VIEWER = HERE / 'viewer' / 'dist'


NAME_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9_.-]*$')


def pretrim(work, cal_path, log):
    """Correct the telemetry poses and intrinsics of an extracted directory."""
    message = apply_trim.apply_file(work / 'frames.json', cal_path, 'thermal')
    if message is None:
        raise ValueError('"trim" on frames that already carry an applied calibration')
    with open(log, 'a') as out:
        out.write('apply_trim: %s\n' % message)


def inputs(plan, base, v):
    """What a variant's result depends on: a finished run is reused only while this is unchanged."""
    data = {k: x for k, x in plan['data'][v['data']].items() if k != 'label'}
    v = {k: x for k, x in v.items() if k != 'desc'}
    mkv = (base / data['mkv']).stat()
    cal = None
    if v.get('trim'):
        cal = hashlib.sha256((base / plan['calibration']).read_bytes()).hexdigest()
    pipeline = hashlib.sha256()
    for name in ('speed_test.py', 'extract_frames.py', 'splat_common.py', 'apply_trim.py', 'telemetry_trim.py',
                 'sfm.py', 'train.py', 'splat_model.py', 'colormaps.py', 'export_web.py', 'viewer/ply2spz.mjs',
                 'viewer/spz-flags.mjs', 'viewer/spz-meta.mjs', 'viewer/package-lock.json'):
        pipeline.update(hashlib.sha256((HERE / name).read_bytes()).digest())
    return dict(variant=v, data=data, mkv=[mkv.st_size, mkv.st_mtime_ns], calibration=cal,
                pipeline=pipeline.hexdigest())


def finished(plan, base, v, out):
    """A variant's result, or None if it has none for its current inputs."""
    try:
        d = out / 'runs' / v['name']
        result = json.loads((d / 'result.json').read_text())
        whole = (d / 'splat.spz').exists() and (d / 'meta.json').exists()
        return result if whole and result.get('inputs') == inputs(plan, base, v) else None
    except (OSError, ValueError):
        return None


def stage(log, argv):
    """Run one tool, appending its output to the log. Returns the seconds it took."""
    t0 = time.time()
    with open(log, 'a') as out:
        out.write('+ %s\n' % shlex.join(argv))
        out.flush()
        subprocess.run(argv, stdout=out, stderr=subprocess.STDOUT, check=True)
    return round(time.time() - t0)


def run_variant(plan, base, v, out):
    """Returns False if the variant already had its result."""
    d = out / 'runs' / v['name']
    options = {}
    for tool in ('extract', 'sfm', 'train'):
        args = v.get(tool, '')
        if not isinstance(args, str):
            raise ValueError(f'"{tool}" arguments must be a string')
        options[tool] = shlex.split(args)
    for tool, flag in (('sfm', '--colmap-dir'), ('train', '--out'), ('train', '--sparse')):
        if any(len(a) > 2 and flag.startswith(a.split('=')[0]) for a in options[tool]):
            raise ValueError(f'"{tool}" cannot set {flag}')
    if finished(plan, base, v, out):
        return False
    used = inputs(plan, base, v)
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    work, log = d / 'work', d / 'log.txt'
    data = plan['data'][v['data']]
    py = sys.executable
    extract = stage(log, [py, str(HERE / 'extract_frames.py'), str(base / data['mkv']), str(work),
                          '--lat', str(data['lat']), '--lon', str(data['lon']),
                          '--step', str(v.get('step', 2))] + options['extract'])
    trim = 0
    if v.get('trim'):
        t0 = time.time()
        pretrim(work, base / plan['calibration'], log)
        trim = round(time.time() - t0)
    sfm_args = [str(work), '--mapper', 'prior'] + options['sfm']
    sfm = stage(log, [py, str(HERE / 'sfm.py')] + sfm_args)
    train = stage(log, [py, str(HERE / 'train.py'), str(work)] + options['train'])
    # not timed: the web splat for the page
    site = d / 'web'
    stage(log, [py, str(HERE / 'export_web.py'), str(work / 'splat'), str(site.resolve()), 'job/splat/run',
                '--title', v['name']])
    for name in ('splat.spz', 'meta.json'):
        shutil.copyfile(site / 'job' / 'splat' / 'run' / name, d / name)
    metrics = json.loads((work / 'splat' / 'metrics.json').read_text())
    views = {kind: {r['name']: r['rmse_c'] for r in rows if math.isfinite(r['rmse_c'])}
             for kind, rows in metrics['views'].items()}
    quality = {kind: [value if math.isfinite(value) else str(value) for value in (row['psnr_db'], row['peak_error_c'])]
               for kind, row in metrics['summary'].items()}
    meta = json.loads((d / 'meta.json').read_text())
    result = dict(extract=extract, trim=trim, sfm=sfm, train=train, total=extract + trim + sfm + train,
                  quality=quality, view_rmse_c=views, hotspot=(meta.get('hotspot') or {}).get('enu'),
                  origin=meta.get('origin'), gaussians=meta.get('gaussians'), inputs=used)
    shutil.rmtree(work)
    shutil.rmtree(site)
    (d / 'result.json').write_text(json.dumps(result))
    return True


def build_site(plan, base, out):
    site = out / 'site'
    site.mkdir(parents=True, exist_ok=True)
    shutil.copytree(VIEWER, site / 'viewer', dirs_exist_ok=True, ignore=shutil.ignore_patterns('*.gz'))
    shutil.copyfile(HERE / 'speed_test.html', site / 'index.html')
    (site / 'splats').mkdir(exist_ok=True)
    results, variants = {}, []
    for v in plan['variants']:
        r = finished(plan, base, v, out)
        if r:
            results[v['name']] = r
    # shifts are from the first variant of the plan for each recording
    first = {}
    for v in plan['variants']:
        first.setdefault(v['data'], v['name'])
    for v in plan['variants']:
        r = results.get(v['name'])
        if r is None:
            continue
        ref = results.get(first[v['data']]) or dict(hotspot=None)
        r = {k: x for k, x in r.items() if k != 'inputs'}
        entry = dict(name=v['name'], data=v['data'], desc=v.get('desc', ''),
                     reference=v['name'] == first[v['data']],
                     label=plan['data'][v['data']].get('label', v['data']), **r)
        # the positions compare only in the same local frame
        if r['hotspot'] and ref['hotspot'] and r.get('origin') == ref.get('origin'):
            entry['shift_m'] = round(math.dist(r['hotspot'], ref['hotspot']), 1)
        dst = site / 'splats' / v['name']
        dst.mkdir(exist_ok=True)
        for name in ('splat.spz', 'meta.json'):
            shutil.copyfile(out / 'runs' / v['name'] / name, dst / name)
        variants.append(entry)
    manifest = site / 'variants.json'
    try:
        previous = json.loads(manifest.read_text())['variants']
    except (OSError, ValueError):
        previous = []
    for entry in previous:
        name = entry['name']
        if NAME_RE.fullmatch(name) and name not in results:
            old = site / 'splats' / name
            if old.is_dir() and not old.is_symlink():
                shutil.rmtree(old)
    manifest.write_text(json.dumps(dict(title=plan.get('title', 'Splat speed tests'),
                                        variants=variants), indent=1))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('plan', type=Path)
    ap.add_argument('out', type=Path)
    ap.add_argument('--only', nargs='+', help='run only these variants')
    args = ap.parse_args()
    plan = json.loads(args.plan.read_text())
    base = args.plan.resolve().parent
    names = [v.get('name') for v in plan['variants']]
    for v in plan['variants']:
        # a name is a directory under OUT/runs
        if not isinstance(v.get('name'), str) or not NAME_RE.match(v['name']) or names.count(v['name']) != 1:
            sys.exit('variant names must be unique, of letters, digits and "_.-": %r' % (v.get('name'),))
        if v.get('data') not in plan['data']:
            sys.exit('%s: no such data %r' % (v['name'], v.get('data')))
        if any(k not in plan['data'][v['data']] for k in ('mkv', 'lat', 'lon')):
            sys.exit('%s: its data needs "mkv", "lat" and "lon"' % v['name'])
        if v.get('trim') and 'calibration' not in plan:
            sys.exit('%s: "trim" needs the plan\'s "calibration"' % v['name'])
    for name in args.only or []:
        if name not in names:
            sys.exit('--only %s: no such variant' % name)
    if not (VIEWER / 'viewer.js').exists():
        sys.exit('build the viewer first: cd %s && npm ci && npm run build' % VIEWER.parent)
    build_site(plan, base, args.out)
    failed = False
    for v in plan['variants']:
        if args.only and v['name'] not in args.only:
            continue
        ran = False
        try:
            ran = run_variant(plan, base, v, args.out)
            result = json.loads((args.out / 'runs' / v['name'] / 'result.json').read_text())
            summary = {k: x for k, x in result.items() if k not in ('inputs', 'view_rmse_c')}
            print('%s: %s' % (v['name'], json.dumps(summary)), flush=True)
        except subprocess.CalledProcessError as e:
            failed = True
            print('%s: FAILED %s (see its log.txt)' % (v['name'], Path(e.cmd[1]).name), flush=True)
        except (OSError, ValueError, KeyError) as e:
            failed = True
            print('%s: FAILED %s' % (v['name'], e), flush=True)
        if ran:
            build_site(plan, base, args.out)
    if failed:
        sys.exit(1)


if __name__ == '__main__':
    main()
