"""Replay a recorded raw thermal mkv as the SITL camera's thermal sensor.

Frames are served at their recorded spacing with the pose, field of view and
rotation recorded with each frame, so the detector sees what the camera saw.
"""
import bisect
import itertools
import json
from operator import itemgetter
import os
import time

MAGIC = 0x41504347
MAX_AGE_MS = 250
# the camera's SITL backend takes less than this much telemetry with a frame
MAX_TELEMETRY = 2048
USED = ('schema', 'pts90k', 'utc_us', 'position', 'velocity', 'vehicle_attitude', 'gimbal_attitude',
        'heading_rad', 'zoom', 'hfov_deg', 'optics', 'replay')


class Replay:
    """What the runner of a replay is told through marker files."""
    def __init__(self):
        self.done = os.environ.get('CAMERA_APP_SITL_REPLAY_DONE')
        # hold the first frame until whoever runs the replay says it is ready for the reports
        self.go = os.environ.get('CAMERA_APP_SITL_REPLAY_GO')
        self.error = os.environ.get('CAMERA_APP_SITL_REPLAY_ERROR')
        # Clock anchors hold frame UTC, monotonic presentation deadline and maximum UTC advance.
        self.clock = os.environ.get('CAMERA_APP_SITL_REPLAY_CLOCK')

    def show(self, scene):
        """Put the recorded pictures in place of the scene's fixture videos."""

    def frame(self):
        """The next frame if one is due, else None."""
        if self.go:
            if not os.path.exists(self.go):
                return None
            self.go = None
        try:
            return self._frame()
        except Exception as error:
            self.failed(error)
            raise

    def failed(self, error):
        if self.error:
            with open(self.error, 'w') as marker:
                marker.write(f'{error}\n')


class ThermalReplay(Replay):
    def __init__(self, path, start=0.0, speed=1.0, ground=None):
        import av
        super().__init__()
        self.container = av.open(path)
        self.stream = self.container.streams.video[0]
        self.start, self.speed, self.ground = start, speed, ground
        self.first_pts = 0
        if start > 0:
            self.first_pts = next((p.pts for p in self.container.demux(self.stream) if p.pts is not None), 0)
            # frames are coded independently, so playback can begin anywhere without decoding to it
            self.container.seek(self.first_pts + int(start / self.stream.time_base), stream=self.stream)
        self.frames = self._frames()
        self.pending = None
        self.began = None
        self.origin = None
        self.utc_offset = None
        self.served = None
        self.presentations = []
        self.count = 0
        self.shown = None

    def utc(self):
        """Recording time now, UTC seconds; None until a frame with a time has been played.

        It follows the frames served, which can be slower than the recording was, and goes
        no further past the last of them than the next frame, or a second after the last.
        """
        if self.served is None:
            return None
        return self.served[0] + min((time.monotonic() - self.served[1]) * self.speed, self.served[2])

    def show(self, scene):
        visible, thermal = scene.paths[:2]
        rgb = os.environ.get('CAMERA_APP_SITL_RGB_REPLAY')
        # Give the thermal stream and its recording a source independent of visible fixtures.
        scene.paths[1] = scene.paths[4] = None
        if thermal not in scene.paths:
            scene.sources.pop(thermal).close()
        scene.sources[None] = RecordedThermal(self)
        if rgb:
            try:
                video = RecordedVideo(rgb, self)
            except Exception as error:
                self.failed(f'{rgb}: {error}')
                raise
            scene.sources[visible].close()
            scene.sources[visible] = video

    @classmethod
    def from_environment(cls):
        path = os.environ.get('CAMERA_APP_SITL_THERMAL_REPLAY')
        if not path:
            return None
        if path in ('synthetic', 'synthetic:steady'):
            return SyntheticReplay(steady=path.endswith('steady'))
        ground = os.environ.get('CAMERA_APP_SITL_REPLAY_GROUND')
        return cls(path, float(os.environ.get('CAMERA_APP_SITL_REPLAY_START', 0)),
                   float(os.environ.get('CAMERA_APP_SITL_REPLAY_SPEED', 1)),
                   None if ground in (None, '') else float(ground))

    def _frames(self):
        # A decoder may return an image some packets after its own. Pair each
        # image with its metadata by presentation time, not by arrival.
        waiting = {}
        for packet in self.container.demux(self.stream):
            if packet.size and packet.pts is not None:
                blob = bytes(packet.get_sidedata('matroska_block_additional'))
                if len(blob) <= 8 or int.from_bytes(blob[:8], 'big') != MAGIC:
                    raise ValueError('recording has no per-frame thermal metadata')
                waiting[packet.pts] = json.loads(blob[8:])
            # the empty packet at the end drains the decoder
            for frame in packet.decode():
                meta = waiting.pop(frame.pts, None)
                if meta is None or (frame.width, frame.height) != (640, 512) or not frame.format.name.startswith('gray16'):
                    raise ValueError('recorded frame is not a 16 bit 640x512 image with its metadata')
                yield (float((frame.pts - self.first_pts) * self.stream.time_base),
                       frame.to_ndarray().astype('<u2', copy=False), meta)

    def _next(self):
        if self.pending is None:
            self.pending = next(self.frames, None)
            if self.pending is None and self.done and not os.path.exists(self.done):
                # tell whoever is running the replay that the recording has been played out
                with open(self.done, 'w') as marker:
                    marker.write('%u\n' % self.count)
        return self.pending

    def metadata(self, meta):
        telemetry = dict(meta.get('telemetry') or {})
        if isinstance(meta.get('optics'), dict):
            telemetry['optics'] = meta['optics']
        telemetry['schema'] = 'apcg.telemetry.v1'
        position = telemetry.get('position') or {}
        fixed = self.ground is not None
        ground = self.ground
        if ground is None and 'alt_amsl_m' in position and 'alt_relative_m' in position:
            # only where the camera has no terrain data: the take-off height
            ground = position['alt_amsl_m'] - position['alt_relative_m']
        for source in ('position', 'vehicle_attitude', 'gimbal_attitude'):
            # the camera does not use a source this old for a frame
            if ((telemetry.get(source) or {}).get('age_ms') or 0) > MAX_AGE_MS:
                telemetry[source] = None
        hfov = meta.get('hfov_deg') or 0
        # Fixed order, flat and numeric: the camera's SITL media backend reads it with sscanf.
        telemetry['replay'] = dict(hfov_deg=hfov, rotation_deg=meta.get('rotation_deg') or 0,
                                   ground_amsl_m=ground if ground is not None else -100000,
                                   ground_fixed=1 if fixed else 0)
        if len(json.dumps(telemetry, separators=(',', ':'))) >= MAX_TELEMETRY:
            # a recording may carry more than the camera's SITL backend takes: keep what it uses
            telemetry = {k: v for k, v in telemetry.items() if k in USED}
        if len(json.dumps(telemetry, separators=(',', ':'))) >= MAX_TELEMETRY:
            raise ValueError('recorded frame telemetry is too long to replay')
        return telemetry

    def _frame(self):
        # frames are never skipped
        now = time.monotonic()
        while True:
            head = self._next()
            if head is None:
                return None
            if self.origin is None:
                if self.start > 0 and head[0] < self.start:
                    self.pending = None
                    continue
                self.origin, self.began = head[0], now
            break
        if (head[0] - self.origin) > (now - self.began) * self.speed:
            return None
        self.pending = None
        self.count += 1
        self.shown = head[1], (head[2].get('rotation_deg') or 0) == 180
        utc = (head[2].get('telemetry') or {}).get('utc_us')
        if utc:
            self.utc_offset = utc * 1e-6 - head[0]
        if self.utc_offset is not None:
            ahead = self._next()
            self.served = head[0] + self.utc_offset, now, ahead[0] - head[0] if ahead else 1
        return head[1], self.metadata(head[2])

    def publish_clock(self, due):
        if self.served is None or not self.clock:
            return
        now = time.monotonic()
        # Keep the current anchor while later frames wait in the presentation queue.
        while len(self.presentations) > 1 and self.presentations[1][1] <= now:
            del self.presentations[0]
        utc, _, limit = self.served
        self.presentations.append((utc, max(now, due), limit))
        with open(self.clock + '.new', 'w') as marker:
            marker.writelines('%.6f %.6f %.6f\n' % anchor for anchor in self.presentations)
        os.replace(self.clock + '.new', self.clock)


class RecordedThermal:
    """The replayed thermal frame as a picture for the thermal video stream."""
    def __init__(self, replay):
        import numpy as np
        self.replay = replay
        self.source = None
        self.image = np.zeros((512, 640, 3), 'uint8')

    def at(self, seconds):
        import numpy as np
        shown = self.replay.shown
        if shown is not None and shown[0] is not self.source:
            self.source = shown[0]
            # the scene's own range, with a small hot source left to saturate
            low, high = np.percentile(self.source, (1, 99.5))
            grey = np.clip((self.source - low) * (255 / max(high - low, 64)), 0, 255).astype('uint8')
            self.image = np.repeat((grey[::-1, ::-1] if shown[1] else grey)[:, :, None], 3, axis=2)
        return self.image

    def close(self):
        pass


class RecordedVideo:
    """A video recorded with the thermal recording, shown at the time being replayed.

    Its frames are placed in time by the UTC timestamps of its MISB KLV stream.
    """
    KEY = bytes.fromhex('060e2b34020b01010e01030101000000')

    def __init__(self, path, replay):
        import numpy as np
        self.replay = replay
        self.path = path
        self._open()
        # UTC less presentation time, from the KLV last read: it need not be the same throughout
        self.offset = None
        # the same for each KLV read since the last seek, by presentation time
        self.klv = []
        # the first KLV may come some way into the file
        if self.data is not None:
            for packet in self.container.demux(self.data):
                self._read_klv(packet)
                if self.offset is not None:
                    break
        if self.offset is None:
            raise ValueError('recorded video has no KLV timestamps to place it by')
        self.first_offset = self.offset
        self._seek_pts(self.stream.start_time or 0)
        self.first_utc = self._utc(self.pending) if self.pending is not None else None
        self.black = np.zeros((self.stream.height, self.stream.width, 3), 'uint8')
        self.image = self.black
        self.end_utc = None
        self.time = self.first_utc
        self.shown = 0

    def _open(self):
        import av
        self.container = av.open(self.path)
        self.stream = self.container.streams.video[0]
        self.stream.thread_count = 4
        self.data = next((s for s in self.container.streams if s.type == 'data'), None)

    def _seek_pts(self, pts):
        if pts == (self.stream.start_time or 0):
            # A TS timestamp seek can land after the first key packet.
            self.container.close()
            self._open()
            self.offset = self.first_offset
        else:
            self.container.seek(pts, stream=self.stream)
        self._restart()

    def _read_klv(self, packet):
        blob = bytes(packet)
        at = 17 + (blob[16] & 127 if len(blob) > 16 and blob[16] & 128 else 0)
        # the precision timestamp is the first item of a local set
        if (packet.pts is not None and blob[:16] == self.KEY and
                blob[at:at+2] == b'\x02\x08' and len(blob) >= at + 10):
            seconds = float(packet.pts * self.data.time_base)
            self.offset = int.from_bytes(blob[at+2:at+10], 'big') * 1e-6 - seconds
            bisect.insort_right(self.klv, (seconds, self.offset), key=itemgetter(0))
            del self.klv[:-2000]

    def _video_packets(self):
        for packet in self.container.demux(self.stream, self.data):
            if packet.stream is self.stream:
                yield packet
            else:
                self._read_klv(packet)

    def _restart(self):
        """Look ahead for KLV while holding only compressed video packets."""
        self.klv = []
        packets, held = self._video_packets(), []
        for packet in packets:
            held.append(packet)
            if self.klv or len(held) >= 30:
                break
        self.frames = (frame for packet in itertools.chain(held, packets)
                       for frame in packet.decode() if frame.pts is not None)
        self.pending = next(self.frames, None)

    def _utc(self, frame):
        # The decoder gives a frame after later packets have been read, so the KLV last
        # read is not the frame's: use the one at the frame's time.
        seconds = float(frame.pts * self.stream.time_base)
        index = bisect.bisect_right(self.klv, seconds, key=itemgetter(0))
        # with none read since the seek, the one last read before it
        return seconds + (self.klv[max(index - 1, 0)][1] if self.klv else self.offset)

    def _seek(self, utc):
        """Bracket the requested UTC using the key frames returned by seeks."""
        base = self.stream.time_base
        start = self.stream.start_time or 0
        second = int(1 / base)
        end = start + self.stream.duration if self.stream.duration else None
        # Aim a second early: a TS seek can land at the next key frame.
        want = int((utc - self.first_offset) / base) - second
        if end is not None:
            want = min(want, end - second)
        want = max(start, want)
        low, high = start, end
        before, after_pts = None, end
        for _ in range(32):
            self._seek_pts(want)
            if self.pending is not None:
                error = utc - self._utc(self.pending)
                if error >= 0:
                    if error <= 2 or (after_pts is not None and 0 <= after_pts - self.pending.pts <= 2 * second):
                        return
                    before = want
                    low = want + 1
                elif want == start:
                    return
                else:
                    high, after_pts = want, self.pending.pts
                    if before is None and error >= -2:
                        want = max(start, want - 2 * second)
                        continue
            else:
                high = want

            if high is None:
                want += max(second, int(error / base))
            elif high - low <= second // 8:
                # Decode from the earlier side when UTC spans more than two
                # seconds between adjacent key frames.
                resume = before if before is not None else start
                if resume != want:
                    self._seek_pts(resume)
                return
            else:
                want = (low + high) // 2
        self.frames, self.pending = iter(()), None

    def at(self, seconds):
        utc = self.replay.utc()
        if utc is None:
            return self.image
        if self.first_utc is None or utc < self.first_utc:
            return self.black
        if utc - self.time > 2 or utc < self.time - 0.01:
            # the time wanted has jumped: the picture held is not of it
            self._seek(utc)
            self.image, self.shown = self.black, 0
            self.end_utc = None
            self.time = utc
        # Hold the current picture through millisecond jitter in the thermal frame timestamps.
        self.time = max(self.time, utc)
        latest = None
        while True:
            if self.pending is None:
                self.pending = next(self.frames, None)
            if self.pending is None or self._utc(self.pending) > utc:
                break
            latest, self.pending = self.pending, None
        if latest is not None:
            self.shown = self._utc(latest)
            self.image = latest.to_ndarray(format='rgb24')
            if self.pending is None:
                duration = latest.duration * self.stream.time_base
                if not duration and self.stream.average_rate:
                    duration = 1 / self.stream.average_rate
                self.end_utc = self.shown + float(duration)
        if self.end_utc is not None and utc >= self.end_utc:
            return self.black
        return self.image

    def close(self):
        self.container.close()


class SyntheticReplay(Replay):
    """A hot target over a quiet scene, seen from straight above; for tests.

    A 5x5 pixel 60 C target at pixel (400, 200) from 2 s to 12 s, then
    nothing, then a second target at pixel (150, 400) with the aircraft 200 m
    further north from 18 s to 24 s.
    With steady the first target is always present.
    """
    LAT, LON, ALT, GROUND, HFOV = -353632610, 1491652300, 700.0, 600.0, 24.2
    PIXEL, PIXEL2 = (400, 200), (150, 400)

    def __init__(self, rate=10.0, steady=False):
        super().__init__()
        self.rate, self.steady = rate, steady
        self.began = None
        self.sent = -1

    def _frame(self):
        import numpy as np
        now = time.monotonic()
        if self.began is None:
            self.began = now
        index = int((now - self.began) * self.rate)
        if index == self.sent:
            return None
        self.sent = index
        seconds = index / self.rate
        rng = np.random.default_rng(index)
        pixels = (18762 + rng.integers(-32, 33, size=(512, 640))).astype('<u2')
        second = 18 <= seconds < 24 and not self.steady
        if 2 <= seconds < 12 or second or self.steady:
            x, y = self.PIXEL2 if second else self.PIXEL
            pixels[y-2:y+3, x-2:x+3] = round((60 + 273.15) * 64)
        lat = self.LAT + (round(200 / 111319.5 * 1e7) if second else 0)
        return pixels, {
            'schema': 'apcg.telemetry.v1', 'utc_us': 1795000000000000 + index * 100000,
            'position': {'lat_e7': lat, 'lon_e7': self.LON, 'alt_amsl_m': self.ALT, 'alt_relative_m': 100.0},
            'vehicle_attitude': {'roll_rad': 0.0, 'pitch_rad': 0.0, 'yaw_rad': 0.0},
            'gimbal_attitude': {'roll_rad': 0.0, 'pitch_rad': -1.5707963, 'yaw_rad': 0.0},
            'replay': {'hfov_deg': self.HFOV, 'rotation_deg': 0, 'ground_amsl_m': self.GROUND, 'ground_fixed': 1}}
