#!/usr/bin/env python3
"""Shared recorder: configuration and FAT size rollover, telemetry continuity and large offsets."""
from pathlib import Path
import json, os, re, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[2]
BINARY = ROOT/'camera_app/tests/test_mp4_rollover'
def run(*args, **kw):
    return subprocess.run(list(map(str,args)),check=True,capture_output=True,text=True,**kw)


def check_config_rollover(root, hevc):
    codec = 'hevc' if hevc else 'h264'
    folder = root / codec
    folder.mkdir()
    chunks = []
    expected_headers = []
    for width in (320, 352):
        source = folder / f'{width}.{codec}'
        encoder = 'x265' if hevc else 'x264'
        params = 'aud=1:bframes=0:keyint=5:min-keyint=5:scenecut=0:repeat-headers=1'
        if hevc:
            params += ':open-gop=0:pools=2:log-level=error'
        run('ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', f'testsrc2=size={width}x240:rate=10',
            '-frames:v', '10', '-c:v', 'lib'+encoder, '-'+encoder+'-params', params, source)
        units = re.split(rb'\x00{2,}\x01', source.read_bytes())[1:]
        headers = {}
        aud_count = 0
        for unit in units:
            kind = (unit[0] >> 1) & 63 if hevc else unit[0] & 31
            if kind == (35 if hevc else 9):
                aud_count += 1
            if kind in ((32, 33, 34) if hevc else (7, 8)):
                headers[kind] = unit
                if width == 352 and aud_count > 1:
                    continue
            if hevc and width == 320 and aud_count > 1 and kind == 33:
                # Same SPS ID, truncated before the picture dimensions.
                unit = b'\x42\x01\x01' + b'\x55' * 12 + b'\x80'
            # Send the new headers separately, then four P pictures before the next IDR.
            if width == 352 and kind in ((19, 20) if hevc else (5,)) and aud_count == 1:
                continue
            chunks.append(b'\x00\x00\x00\x01' + unit)
        expected_headers.append(headers)
    stream = folder / f'change.{codec}'
    stream.write_bytes(b''.join(chunks))
    first = folder / 'video.mp4'
    second = folder / 'video_part0002.mp4'
    result = run(BINARY, stream, first, 0xef53, 'change')
    assert 'parameter-set change (4 frames dropped)' in result.stderr, result.stderr
    assert sorted(folder.glob('*.mp4')) == [first, second], f'{codec} configuration rollover'
    for part, width, count, headers in zip((first, second), (320, 352), (10, 5), expected_headers):
        probe = json.loads(run('ffprobe', '-v', 'error', '-select_streams', 'v:0', '-show_frames',
            '-show_entries', 'frame=key_frame,width,height:stream=codec_tag_string', '-of', 'json', part).stdout)
        assert probe['streams'][0]['codec_tag_string'] == ('hvc1' if hevc else 'avc1')
        frames = probe['frames']
        assert len(frames) == count and frames[0]['key_frame'] == 1
        assert all((f['width'], f['height']) == (width, 240) for f in frames)
        data = part.read_bytes()
        entry = data.index(b'hvc1' if hevc else b'avc1', data.index(b'stsd'))
        assert int.from_bytes(data[entry+28:entry+30], 'big') == width
        pos = data.index(b'hvcC' if hevc else b'avcC')
        config = data[pos+4:pos-4+int.from_bytes(data[pos-4:pos], 'big')]
        for unit in headers.values():
            assert len(unit).to_bytes(2, 'big') + unit in config
        other_headers = expected_headers[1 if part == first else 0]
        for kind, unit in other_headers.items():
            if unit != headers[kind]:
                assert len(unit).to_bytes(2, 'big') + unit not in config
        assert not run('ffmpeg', '-v', 'error', '-xerror', '-i', part, '-f', 'null', '-').stderr
    print(f'PASS {codec} configuration rollover at next IDR')

with tempfile.TemporaryDirectory(prefix='mp4-rollover-') as temp:
    root=Path(temp); fixture=root/'input.h264'
    for hevc_codec in (True, False):
        check_config_rollover(root, hevc_codec)
    run('ffmpeg','-v','error','-f','lavfi','-i','testsrc2=size=320x240:rate=10','-t','12',
        '-c:v','libx264','-x264-params','aud=1:bframes=0:slices=4:keyint=10:min-keyint=10:scenecut=0',
        '-pix_fmt','yuv420p','-f','h264',fixture)
    hevc = root / "input.hevc"
    run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=10",
        "-t", "12", "-c:v", "libx265", "-x265-params",
        "aud=1:bframes=0:keyint=10:min-keyint=10:scenecut=0:pools=2:log-level=error", hevc)
    env=dict(os.environ,CAMERA_APP_RECORD_SEGMENT_BYTES='65536')
    for name,fs in [('fat',0x4d44),('exfat',0x2011bab0),('ext4',0xef53),('fuse',0x65735546),('fat-hevc',0x4d44)]:
        path=root/name;path.mkdir();video=path/'video.mp4'
        result=run(BINARY,hevc if name=='fat-hevc' else fixture,video,fs,'normal',env=env)
        expected=int(result.stdout.strip().split('=')[1]); assert expected==120
        files=sorted(path.glob('*.mp4'))
        assert (len(files)>1)==(fs==0x4d44), (name,files)
        rows=[]
        for file in files:
            probe=json.loads(run('ffprobe','-v','error','-select_streams','v:0','-show_frames',
                '-show_entries','frame=key_frame,width,height','-of','json',file).stdout)['frames']
            assert probe[0]['key_frame']==1
            assert all((p['width'],p['height'])==(320,240) for p in probe)
            assert not run('ffmpeg','-v','error','-i',file,'-f','null','-').stderr
            meta=file.with_suffix('.jsonl')
            run('python3',ROOT/'tools/video_telemetry.py',file,'--output',meta)
            records=[json.loads(s) for s in meta.read_text().splitlines()]
            assert len(records)==len(probe)
            assert [r['pts90k'] for r in records]==[i*9000 for i in range(len(records))]
            assert all(r['vehicle_attitude'] and r['gimbal_attitude'] and abs(r['hfov_deg']-54.7)<.001 for r in records)
            rows+=records
        assert len(rows)==expected
        assert [r['position']['lat_e7'] for r in rows]==[-353632610+i for i in range(expected)]
        print(f'PASS {name}: {len(files)} files, {len(rows)} frames, decoder headers and continuous telemetry')
    for name,fs in [('fat',0x4d44),('exfat',0x2011bab0),('ext4',0xef53),('fuse',0x65735546),('fat-hevc',0x4d44)]:
        path=root/('misb-'+name);path.mkdir();video=path/'video.ts'
        result=run(BINARY,hevc if name=='fat-hevc' else fixture,video,fs,'normal','misb',env=env)
        expected=int(result.stdout.strip().split('=')[1]); assert expected==120
        files=sorted(path.glob('*.ts'))
        assert (len(files)>1)==(fs==0x4d44), (name,files)
        count=0
        for file in files:
            frames=json.loads(run('ffprobe','-v','error','-select_streams','v:0','-show_frames',
                '-show_entries','frame=key_frame,width,height','-of','json',file).stdout)['frames']
            assert frames[0]['key_frame']==1
            assert all((p['width'],p['height'])==(320,240) for p in frames)
            assert not run('ffmpeg','-v','error','-i',file,'-map','0:v:0','-f','null','-').stderr
            packets=json.loads(run('ffprobe','-v','error','-show_packets',
                '-show_entries','packet=codec_type,pts','-of','json',file).stdout)['packets']
            vpts=[p['pts'] for p in packets if p['codec_type']=='video']
            kpts=[p['pts'] for p in packets if p['codec_type']=='data']
            assert vpts==kpts==list(range(0,len(frames)*9000,9000))
            count+=len(frames)
        assert count==expected
        print(f'PASS MISB {name}: {len(files)} files, {count} frames, cached decoder headers and synchronous KLV')
    collision=root/'collision';collision.mkdir()
    existing=collision/'video_part0002.mp4';existing.write_bytes(b'preserve existing recording')
    run(BINARY,fixture,collision/'video.mp4',0x4d44,'collision',env=env)
    assert existing.read_bytes()==b'preserve existing recording'
    existing_ts=collision/'video_part0002.ts';existing_ts.write_bytes(b'preserve MISB recording')
    run(BINARY,fixture,collision/'video.ts',0x4d44,'collision','misb',env=env)
    assert existing_ts.read_bytes()==b'preserve MISB recording'
    run(BINARY,fixture,root/'fs-error.mp4',-1,'normal',env=env)
    assert not (root/'fs-error.mp4').exists()
    print('PASS collision and filesystem detection errors preserve recordings')
    if '--large' in __import__('sys').argv:
        env.pop('CAMERA_APP_RECORD_SEGMENT_BYTES')
        for name,fs,mode in [('fat-large',0x4d44,'large'),('exfat-large',0x2011bab0,'large'),('fat-no-idr',0x4d44,'no-idr'),
                             ('fat-hevc-no-idr',0x4d44,'no-idr')]:
            path=root/name;path.mkdir()
            run(BINARY,hevc if 'hevc' in name else fixture,path/'video.mp4',fs,mode,env=env)
            sizes=[p.stat().st_size for p in sorted(path.glob('*.mp4'))]
            if name=='fat-large':
                assert len(sizes)==2 and (4*1024**3-64*1024**2)<=sizes[0]<2**32
            elif name=='exfat-large': assert len(sizes)==1 and sizes[0]>2**32
            else: assert len(sizes)==1 and sizes[0]<2**32
            print(f'PASS {name}: sparse file sizes {sizes}')
