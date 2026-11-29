"""Replay a recorded raw thermal mkv as the SITL camera's thermal sensor.

Frames are served at their recorded spacing with the pose, field of view and
rotation recorded with each frame, so the detector sees what the camera saw.
"""
import json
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

    def frame(self):
        """The next frame if one is due, else None."""
        if self.go:
            if not os.path.exists(self.go):
                return None
            self.go = None
        try:
            return self._frame()
        except Exception as error:
            if self.error:
                with open(self.error, 'w') as marker:
                    marker.write('%s\n' % error)
            raise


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
        self.count = 0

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
                pixels = frame.to_ndarray()
                if meta is None or pixels.shape != (512, 640) or pixels.dtype.itemsize != 2:
                    raise ValueError('recorded frame is not a 16 bit 640x512 image with its metadata')
                yield float((frame.pts - self.first_pts) * self.stream.time_base), pixels.astype('<u2', copy=False), meta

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
        return head[1], self.metadata(head[2])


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
