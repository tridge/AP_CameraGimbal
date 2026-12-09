#!/usr/bin/env python3
"""Live camera image processing for simple fixtures and optional map3d terrain.

The private socket carries one JSON pose/control request followed by four
length/keyframe headers (network-order uint32 pairs) and Annex-B access units.
Optional encodings have zero length when unused. Requested still images follow
as length-prefixed JPEGs. Only one request is outstanding at a time.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from functools import partial
from fractions import Fraction
import json
import math
import os
import queue
import socket
import struct
import sys
import time
from types import SimpleNamespace


def camera_vectors(roll, pitch, yaw):
    """Level-referenced gimbal roll/pitch, earth yaw, radians -> ENU forward/up."""
    sr, cr = math.sin(roll), math.cos(roll)
    sp, cp = math.sin(pitch), math.cos(pitch)
    sy, cy = math.sin(yaw), math.cos(yaw)
    return ((cp * sy, cp * cy, sp),
            (sr * cy - cr * sp * sy, -sr * sy - cr * sp * cy, cr * cp))


def set_camera_fov(camera, hfov, output_aspect, thermal_aspect=None):
    # The MT11 stretches its 5:4 thermal sensor to a 16:9 encoded image.
    # Preserve the sensor's rays and let the viewport stretch the pixels.
    aspect = thermal_aspect if thermal_aspect is not None else output_aspect
    camera.SetUseExplicitAspectRatio(thermal_aspect is not None)
    camera.SetExplicitAspectRatio(aspect)
    camera.SetViewAngle(math.degrees(2 * math.atan(math.tan(math.radians(hfov) / 2) / aspect)))


def env_int(name, default, minimum, maximum):
    value = int(os.environ.get(name, default))
    if not minimum <= value <= maximum:
        raise ValueError(f'{name} must be {minimum}..{maximum}')
    return value


def dependencies(terrain_mode=True):
    # Optional imports stay out of the ordinary SITL build and launcher.
    global av, np, vtk, numpy_support, terrain, mp_tile, camera_pose, ImageControls, apply_overlay
    import av
    import numpy as np
    import cv2
    if __package__:
        from .image_controls import ImageControls, apply_overlay
    else:
        from image_controls import ImageControls, apply_overlay
    cv2.setNumThreads(1)  # encoders already run in parallel; avoid CPU oversubscription
    if not terrain_mode:
        return
    import vtk
    from vtkmodules.util import numpy_support
    from MAVProxy.modules.mavproxy_map3d import terrain
    from MAVProxy.modules.mavproxy_map import mp_tile
    from MAVProxy.modules.lib.video_telemetry import camera_pose


class FrameResults(queue.Queue):
    """Limit VTK uploads per frame; downloads/decodes continue in the background."""
    def begin_frame(self):
        self.deadline = time.monotonic() + 0.008
        # VTK defers OpenGL uploads until Render(), so the CPU deadline alone
        # does not bound their cost. Spread new meshes/textures across frames.
        self.remaining = 1

    def get_nowait(self):
        if self.remaining <= 0 or time.monotonic() >= self.deadline:
            raise queue.Empty
        self.remaining -= 1
        return super().get_nowait()


def stable_texture_request(tile, fine, campos, screen_h, mt, fov_deg=30.0):
    """Use stable full-tile texture LODs instead of rebuilding each pixel size."""
    west, south, east, north = tile.bbox
    mid = (north + south) / 2
    distance = math.sqrt(sum((campos[i] - tile.center[i]) ** 2 for i in range(3)))
    gsd = max(0.3, distance * 2 * math.tan(math.radians(fov_deg) / 2) / screen_h)
    zoom_float = math.log2(2 * math.pi * terrain.R * math.cos(math.radians(mid)) / (gsd * 256))
    zoom = max(mt.min_zoom, min(mt.max_zoom, round(zoom_float)))
    wanted_width = math.radians(east - west) * terrain.R * math.cos(math.radians(mid)) / gsd
    maximum = 2048 if fine else 1024
    width = min(maximum, 2 ** math.ceil(math.log2(max(256, wanted_width))))
    if tile.tex_key is not None:
        old_zoom, old_width = tile.tex_key
        if old_width * 0.4 <= wanted_width <= old_width * 1.25:
            width = old_width
        if abs(zoom_float - old_zoom) < 0.75:
            zoom = old_zoom
    # Do not fetch detail that the output texture cannot represent.
    zoom = min(zoom, math.ceil(math.log2(360 * width / ((east - west) * 256))))
    key = (zoom, width)
    if key == tile.tex_key:
        return None
    return key, (west, south, east, north, zoom, width)


def make_manager(renderer, tiles, lat, lon, height, radius):
    class PrefetchTerrain(terrain.TerrainManager):
        vehicle = None
        ahead = None

        def update(self, tc):
            # map3d optimizes texture resolution for a settled view. Continuous
            # flight needs quantized LODs, not a new texture for each width.
            for key, tile in self.tiles.items():
                if 'texture_request' not in tile.__dict__:
                    tile.texture_request = partial(stable_texture_request, tile,
                                                   key[0] == self.zoom_fine)
            return super().update(tc)

        def _worker(self):
            # Keep map3d's network/mesh/cache pipeline, with larger close-range
            # drapes for video. Never fetch imagery finer than the output
            # texture: the map implementation would downsample it away.
            while not self.stop:
                try:
                    kind, jid, payload = self.jobs.get(timeout=0.2)
                except queue.Empty:
                    continue
                try:
                    if kind == 'decode':
                        self.results.put(('decode', jid, terrain.decode_terrain(*payload)))
                    else:
                        tilekey, tkey, params, priority = payload
                        west, south, east, north, zoom, width = params
                        useful_zoom = math.ceil(math.log2(360 * width / ((east - west) * 256)))
                        zoom = min(zoom, useful_zoom)
                        params = (west, south, east, north, zoom, width)
                        img = terrain.build_texture_image(self.mt, self.tex_lock, *params, priority)
                        self.results.put(('texture', jid, (img, (tilekey, tkey, params, priority))))
                except Exception as error:
                    self.results.put(('error', jid, error))

        def desired_set(self, lat, lon):
            # The LOD rings depend on tile coordinates, not each small pose
            # change. Rebuilding all three rings for every completed texture
            # used several milliseconds per frame at full resolution.
            if not hasattr(self, 'tile_sets'):
                self.tile_sets = {}
            want = set()
            for center in ((lat, lon), self.vehicle, self.ahead):
                if center is not None:
                    y, x = center
                    key = (self.g.LonLatToTile(x, y, self.zoom_fine),
                           self.zoom_fine, self.fine_radius, self.lod_min, self.ring)
                    if key not in self.tile_sets:
                        if len(self.tile_sets) >= 32:
                            self.tile_sets.clear()
                        self.tile_sets[key] = super().desired_set(*center)
                    want.update(self.tile_sets[key])
            return want

    manager = PrefetchTerrain(renderer, tiles, lat, lon, screen_h=height,
                              fine_radius=radius, lod_min=9, shading=False)
    # Workers start empty and use self.results at completion.
    manager.results = FrameResults()
    return manager


class MotionFilter:
    """Integrate velocity, gradually correcting small sample/arrival errors."""
    def __init__(self, limit, wrap=None):
        self.limit = np.asarray(limit)
        self.wrap = wrap
        self.value = None
        self.time = None

    def update(self, target, rates, now, sample_time, horizon):
        target = np.asarray(target, dtype=float)
        if self.value is None or now < self.time or now - self.time > 1:
            self.value, self.time = target.copy(), now
            return target.copy()
        # Stop both integration and corrections at the prediction horizon.
        dt = max(0, min(now, sample_time + horizon) - min(self.time, sample_time + horizon))
        predicted = self.value + np.asarray(rates) * dt
        error = target - predicted
        if self.wrap is not None:
            period = self.wrap
            error = (error + period / 2) % period - period / 2
        if np.any(np.abs(error) > self.limit):
            predicted = target.copy()  # teleport or deliberate large orientation change
        else:
            predicted += error * (-math.expm1(-dt / 0.15))
        self.value, self.time = predicted, now
        return predicted.copy()


class PosePredictor:
    """Predict the render-time pose without buffering future telemetry samples."""
    HORIZON = 0.25

    def __init__(self):
        self.history = {}
        self.filters = {}

    def angles(self, key, sample, now, horizon=None):
        if horizon is None:
            horizon = self.HORIZON
        angles = np.array([sample[k + '_rad'] for k in ('roll', 'pitch', 'yaw')])
        age = max(0, sample.get('age_ms', 0)) / 1000
        stamp = now - age
        previous = self.history.get(key)
        rates = np.zeros(3)
        if previous is not None:
            old_stamp, old_angles, rates = previous
            dt = stamp - old_stamp
            # Millisecond timestamp rounding can move the same sample slightly.
            if dt > 0.005:
                rates = ((angles - old_angles + math.pi) % (2 * math.pi) - math.pi) / dt
                if dt > 1.0:
                    rates = np.zeros(3)
                self.history[key] = (stamp, angles.copy(), rates)
            elif dt < -0.005:
                rates = np.zeros(3)
                self.history[key] = (stamp, angles.copy(), rates)
        else:
            self.history[key] = (stamp, angles.copy(), rates)
        rates = rates.copy()
        # AUTOPILOT_STATE supplies earth-frame yaw rate. ATTITUDE fallback is
        # converted from body rates by the MAVLink receiver. Gimbal metadata
        # carries the backend's vehicle-relative yaw rate; prefer it to noisy
        # differences of quantised feedback angles. Legacy records still use
        # the finite-difference estimate above.
        yaw_rate = sample.get('yaw_rate_rad_s')
        if isinstance(yaw_rate, (int, float)) and math.isfinite(yaw_rate):
            rates[2] = yaw_rate
        target = angles + rates * min(age, horizon)
        observer = self.filters.setdefault(key, MotionFilter([math.pi / 4] * 3, 2 * math.pi))
        predicted = observer.update(target, rates, now, stamp, horizon)
        return (predicted + math.pi) % (2 * math.pi) - math.pi

    def pose(self, record, now=None):
        pose = camera_pose(record)
        if pose is None:
            self.history.clear()
            self.filters.clear()
            return None
        if now is None:
            # Request PTS is sampled with the metadata, before IPC/render delay.
            # Use it to reconstruct stable sample times from their ages.
            pts = record.get('pts90k')
            now = (pts / 90000 if isinstance(pts, (int, float)) and math.isfinite(pts)
                   else time.monotonic())
        # The producer renders ahead of its scheduled presentation time.
        # Extend source ages, without changing the raw recorded telemetry.
        lead = max(0, min(self.HORIZON * 1000, record.get('prediction_ms', 0)))
        # The freshness allowance applies at request time. Rendering ahead
        # must not consume it: a 150 ms lead otherwise freezes 4 Hz position
        # prediction halfway between updates despite the link being healthy.
        horizon = self.HORIZON + lead / 1000
        record = dict(record)
        for key in ('position', 'vehicle_attitude', 'gimbal_attitude'):
            record[key] = dict(record[key], age_ms=record[key].get('age_ms', 0) + lead)
        lat, lon, alt = pose[:3]
        position = record['position']
        velocity = record.get('velocity') or {}
        speeds = [velocity.get(k) for k in ('vn_m_s', 've_m_s', 'vd_m_s')]
        if (all(isinstance(v, (int, float)) and math.isfinite(v) for v in speeds) and
                0 <= velocity.get('age_ms', 0) <= 10000):
            dt = min(max(0, position.get('age_ms', 0)) / 1000, horizon)
            north, east, down = speeds
            rates = [math.degrees(north / terrain.R),
                     math.degrees(east / (terrain.R * max(0.01, math.cos(math.radians(pose[0]))))),
                     -down]
            lat += rates[0] * dt
            lon += rates[1] * dt
            lon = (lon + 180) % 360 - 180
            lat = max(-90, min(90, lat))
            alt -= down * dt
            observer = self.filters.setdefault('position', MotionFilter([0.001, 0.001, 100]))
            lat, lon, alt = observer.update([lat, lon, alt], rates, now,
                                            now - position.get('age_ms', 0) / 1000, horizon)
        else:
            self.filters.pop('position', None)
        vehicle = self.angles('vehicle', record['vehicle_attitude'], now, horizon)
        self.vehicle_angles = vehicle.copy()
        gimbal = self.angles('gimbal', record['gimbal_attitude'], now, horizon)
        return (lat, lon, alt, math.degrees(gimbal[0]), math.degrees(gimbal[1]),
                math.degrees(gimbal[2] + vehicle[2]) % 360)


class Scene:
    def __init__(self, sizes, downloads=16, radius=2):
        self.predictor = PosePredictor()
        self.controls = ImageControls()
        self.sizes = sizes
        self.radius = radius
        self.ren = vtk.vtkRenderer()
        self.ren.SetBackground(0.35, 0.55, 0.8)
        self.window = vtk.vtkRenderWindow()
        self.window.SetOffScreenRendering(1)
        self.window.SetMultiSamples(0)
        self.window.AddRenderer(self.ren)
        self.window_size = (max(640, max(w for w, _ in sizes)), max(512, max(h for _, h in sizes)))
        self.window.SetSize(*self.window_size)
        self.capture = vtk.vtkWindowToImageFilter()
        self.capture.SetInput(self.window)
        self.capture.SetInputBufferTypeToRGB()
        self.capture.ReadFrontBufferOff()
        self.capture.ShouldRerenderOff()
        # Use map3d's tile fetching/cache implementation. ESRI is an additional
        # service here; an existing mp_tile service may be selected instead.
        mp_tile.TILE_SERVICES.setdefault('EsriWorldImagery',
            'https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/tile/${ZOOM}/${Y}/${X}')
        service = os.environ.get('CAMERA_GIMBAL_SITL_IMAGERY', 'EsriWorldImagery')
        self.tiles = mp_tile.MPTile(service=service, tile_delay=0.02,
                                    download_threads=downloads, cache_size=2048)
        self.manager = None
        self.below_ground = False
        self.previous = None
        self.rendered = {}
        self.last_update = 0
        self.last_redrape = 0
        self.tc = SimpleNamespace(cam=self.ren.GetActiveCamera(), pos=(0, 0, 0), focal=(0, 0, 0))
        print(f'SITL terrain: {terrain.QUANTIZED_BASE}; {service}; '
              f'{downloads} imagery and 6 terrain workers; prefetch radius {radius}',
              file=sys.stderr, flush=True)

    def update(self, record):
        self.rendered = {}
        self.raw_frames = {}
        self.below_ground = False
        pose = self.predictor.pose(record)
        self.pose = pose
        if pose is None:
            return False
        lat, lon, alt, roll, pitch, yaw = pose
        if self.manager is None:
            # ArduPilot reports 0, 0 before it has a position: not an origin.
            if not (record['position']['lat_e7'] or record['position']['lon_e7']):
                return False
            self.manager = make_manager(self.ren, self.tiles, lat, lon,
                                        max(h for _, h in self.sizes), self.radius)
        manager = self.manager
        forward, up = camera_vectors(*map(math.radians, (roll, pitch, yaw)))
        pos = terrain.enu(lat, lon, alt, manager.lat0, manager.lon0)
        # Keep the visible ground and a ten-second flight corridor cached.
        now = time.monotonic()
        manager.vehicle = (lat, lon)
        manager.ahead = (lat, lon)
        if self.previous is not None:
            old_time, old_lat, old_lon = self.previous
            dt = now - old_time
            if dt > 0.1:
                dlat, dlon = lat - old_lat, lon - old_lon
                distance = math.hypot(math.radians(dlat) * terrain.R,
                                      math.radians(dlon) * terrain.R * math.cos(math.radians(lat)))
                # Teleports must not queue an unbounded corridor.
                factor = min(10 / dt, 3000 / max(1, distance))
                manager.ahead = (lat + dlat * factor, lon + dlon * factor)
        if self.previous is None or now - self.previous[0] >= 0.5:
            self.previous = (now, lat, lon)
        agl = max(20, (record.get('position') or {}).get('alt_relative_m', 100))
        distance = min(5000, max(100, agl / max(0.05, -forward[2])))
        self.tc.pos = pos
        self.tc.focal = tuple(pos[i] + forward[i] * distance for i in range(3))
        cam = self.tc.cam
        cam.SetPosition(*pos)
        cam.SetFocalPoint(*self.tc.focal)
        cam.SetViewUp(*up)
        # Terrain prefetch uses the normal viewport; a previous thermal render
        # must not leave the camera's narrower explicit aspect active here.
        cam.SetUseExplicitAspectRatio(False)
        cam.SetClippingRange(0.5, 150000)
        # Terrain's texture LOD uses a vertical FOV. Use the narrowest stream
        # so zooming either view requests enough imagery for both encoders.
        vfov = min(math.degrees(2 * math.atan(math.tan(math.radians(f) / 2) * h / w))
                   for f, (w, h) in zip(record['fov'], self.sizes) if 0 < f < 180)
        cam.SetViewAngle(vfov)
        if now - self.last_update >= 0.5:
            manager.update(self.tc)
            self.last_update = now
        # process() calculates the desired terrain set even with an empty
        # result queue. Avoid that work in the steady-state video loop.
        if (not manager.results.empty() or manager.redrape_pending or
                self.tiles.download_revision() != manager.download_revision):
            manager.results.begin_frame()
            manager.process(self.tc)
        # map3d refreshes placeholders after its complete download queue drains.
        # A flying camera keeps requesting tiles: publish completed imagery
        # progressively instead of waiting for distant prefetches to finish.
        if (manager.redrape_pending and now - self.last_redrape >= 1 and
                not any(jid[0] == 'T' for jid in manager.inflight)):
            for tile in manager.tiles.values():
                tile.tex_key = None
            manager.redrape_pending = False
            manager.update(self.tc)
            self.last_redrape = now
        # Compare the predicted camera position with the mesh actually drawn,
        # not altitude relative to home (which is not height above terrain).
        ground = manager.height_at(lat, lon)
        self.below_ground = ground is not None and pos[2] < ground
        return True

    @staticmethod
    def below_ground_image(width, height):
        import cv2
        image = np.full((height, width, 3), (139, 90, 43), dtype=np.uint8)
        text = 'Below Ground'
        font = cv2.FONT_HERSHEY_SIMPLEX
        scale = min(width / 500, height / 180)
        thickness = max(1, round(scale * 2))
        (tw, th), _ = cv2.getTextSize(text, font, scale, thickness)
        cv2.putText(image, text, ((width - tw) // 2, (height + th) // 2),
                    font, scale, (245, 235, 220), thickness, cv2.LINE_AA)
        return image

    def render(self, stream, record, valid):
        width, height = self.sizes[stream]
        if not valid:
            import cv2
            image = np.zeros((height, width, 3), dtype=np.uint8)
            cv2.putText(image, 'SITL: waiting for vehicle and gimbal telemetry',
                        (12, height // 2), cv2.FONT_HERSHEY_SIMPLEX,
                        width / 1100, (230, 230, 230), 1, cv2.LINE_AA)
            return image
        if self.below_ground:
            # Keep the warning legible in every display/recording/still view,
            # regardless of exposure settings or the thermal palette.
            return self.below_ground_image(width, height)
        hfov, thermal = record['fov'][stream], record['thermal'][stream]
        if thermal:
            import cv2
            samples = self.raw_thermal(record, valid, hfov)
            display = self.controls.thermal_display(samples, record.get('image', {}))
            return cv2.resize(display, (width, height), interpolation=cv2.INTER_LINEAR)
        cached = self.rendered.get((hfov, thermal))
        if cached is not None:
            old_width, old_height, image = cached
            if old_width >= width and old_height >= height:
                # A8 has two encodings of one sensor. Reuse the render, avoiding
                # a second VTK pass and framebuffer resize on every frame.
                import cv2
                return cv2.resize(image, (width, height), interpolation=cv2.INTER_AREA)
        image = self.render_sensor(width, height, hfov)
        image = self.controls.apply(image, record.get('image', {}), False)
        self.rendered[hfov, thermal] = (width, height, image)
        return image

    def render_sensor(self, width, height, hfov, thermal_aspect=None):
        if not math.isfinite(hfov) or not 0 < hfov < 180:
            return np.zeros((height, width, 3), dtype=np.uint8)
        if self.below_ground:
            return self.below_ground_image(width, height)
        # Keep the framebuffer allocation stable; native thermal is always
        # 640x512, then stretched for the display encodings like the MT11.
        viewport = (0, 0, width / self.window_size[0], height / self.window_size[1])
        self.ren.SetViewport(*viewport)
        self.capture.SetViewport(*viewport)
        set_camera_fov(self.tc.cam, hfov, width / height, thermal_aspect)
        self.window.Render()
        self.capture.Modified()
        self.capture.Update()
        image = numpy_support.vtk_to_numpy(self.capture.GetOutput().GetPointData().GetScalars())
        return np.ascontiguousarray(image.reshape(height, width, 3)[::-1])

    def raw_thermal(self, record, valid, hfov=None):
        hfov = record['fov'][1] if hfov is None else hfov
        if hfov not in self.raw_frames:
            image = (self.render_sensor(640, 512, hfov, 640/512) if valid else
                     np.zeros((512, 640, 3), dtype=np.uint8))
            self.raw_frames[hfov] = self.controls.synthetic_thermal(image)
        return self.raw_frames[hfov]

    def thermal_metadata(self, record):
        # Preserve the render request's clock and source ages, with the actual
        # virtual camera pose (including prediction) used to generate pixels.
        import copy
        keys = ('schema', 'pts90k', 'utc_us', 'position', 'velocity',
                'vehicle_attitude', 'gimbal_attitude', 'heading_rad', 'zoom', 'hfov_deg')
        result = {key: copy.deepcopy(record.get(key)) for key in keys}
        result['schema'] = 'apcg.telemetry.v1'
        result['utc_us'] += record.get('prediction_ms', 0) * 1000
        result['hfov_deg'] = record['fov'][1]
        result['render_source_age_ms'] = {key: (record.get(key) or {}).get('age_ms')
                                         for key in ('position', 'velocity', 'vehicle_attitude', 'gimbal_attitude')}
        if self.pose is None:
            for key in ('position', 'velocity', 'vehicle_attitude', 'gimbal_attitude'):
                result[key] = None
        else:
            lat, lon, alt, roll, pitch, yaw = self.pose
            position = result['position']
            position['alt_relative_m'] += alt-position['alt_amsl_m']
            position.update(lat_e7=round(lat*1e7), lon_e7=round(lon*1e7), alt_amsl_m=alt, age_ms=0)
            vehicle = result['vehicle_attitude']
            vehicle.update(zip(('roll_rad', 'pitch_rad', 'yaw_rad'), self.predictor.vehicle_angles))
            vehicle['age_ms'] = 0
            result['gimbal_attitude'].update(roll_rad=math.radians(roll), pitch_rad=math.radians(pitch),
                yaw_rad=(math.radians(yaw)-vehicle['yaw_rad']+math.pi) % (2*math.pi)-math.pi, age_ms=0)
        return result

    def close(self):
        if self.manager:
            self.manager.shutdown()
        self.window.Finalize()


class Fixture:
    """Loop a source video at its original rate, retaining only the current frame."""
    def __init__(self, path):
        self.path = path
        self.container = None
        self.index = -1
        self.loop_frames = None
        self.open()

    def open(self):
        if self.container:
            self.container.close()
        self.container = av.open(self.path)
        stream = self.container.streams.video[0]
        stream.thread_count = 2
        # Raw H264/HEVC has no container timestamps; average_rate can be the
        # demuxer's 25 fps placeholder even when the bitstream specifies 20.
        raw = self.container.format.name in ('h264', 'hevc')
        self.rate = float((stream.guessed_rate if raw else stream.average_rate)
                          or stream.guessed_rate or stream.average_rate or 10)
        self.loop_index = 0
        self.frames = iter(self.container.decode(video=0))

    def at(self, seconds):
        target = int(seconds * self.rate)
        latest = None
        while self.index < target:
            # Once the loop length is known, whole missed loops have identical
            # pixels. Skip them instead of making a slow renderer decode an
            # ever-growing backlog after a scheduling pause.
            if self.loop_frames:
                self.index += ((target - self.index) // self.loop_frames) * self.loop_frames
                if self.index == target:
                    break
            frame = next(self.frames, None)
            if frame is None:
                if not self.loop_index:
                    raise ValueError(f'Empty video fixture: {self.path}')
                self.loop_frames = self.loop_index
                self.open()
                continue
            latest = frame
            self.loop_index += 1
            self.index += 1
        # Dropped frames still advance the decoder, but need no RGB conversion.
        if latest is not None:
            self.image = latest.to_ndarray(format='rgb24')
        return self.image

    def close(self):
        self.container.close()


class FixtureScene:
    def __init__(self, sizes):
        self.sizes = sizes
        self.controls = ImageControls()
        self.manager = None
        self.tiles = SimpleNamespace(tiles_pending=lambda: 0)
        first = os.environ.get('CAMERA_APP_SITL_VIDEO1')
        second = os.environ.get('CAMERA_APP_SITL_VIDEO2') or first
        third = os.environ.get('CAMERA_APP_SITL_VIDEO3') or first
        if not first:
            raise ValueError('Simple video requires CAMERA_APP_SITL_VIDEO1')
        self.sources = {path: Fixture(path) for path in set((first, second, third))}
        self.paths = [first, second, third, first, second]
        self.started = None

    def update(self, record):
        pts = record['pts90k'] / 90000
        if self.started is None:
            self.started = pts
        self.images = {path: source.at(pts - self.started) for path, source in self.sources.items()}
        self.rendered = {}
        return True

    def render(self, stream, record, valid):
        import cv2
        width, height = self.sizes[stream]
        thermal = record['thermal'][stream]
        path = self.paths[stream]
        fov = record['fov'][stream]
        key = path, thermal, fov
        cached = self.rendered.get(key)
        if cached is not None and cached.shape[1] >= width and cached.shape[0] >= height:
            return cv2.resize(cached, (width, height), interpolation=cv2.INTER_AREA)
        image = self.images[path]
        if not thermal:
            ratio = max(1, math.tan(math.radians(record.get('base_fov', fov)) / 2) /
                        math.tan(math.radians(fov) / 2))
            h, w = image.shape[:2]
            cw, ch = max(1, round(w / ratio)), max(1, round(h / ratio))
            x, y = (w - cw) // 2, (h - ch) // 2
            image = image[y:y + ch, x:x + cw]
        image = cv2.resize(image, (width, height), interpolation=cv2.INTER_LINEAR)
        image = self.controls.apply(image, record.get('image', {}), thermal)
        self.rendered[key] = image
        return image

    def close(self):
        for source in self.sources.values():
            source.close()


class Encoder:
    def __init__(self, size, fps, codec='h264'):
        hevc = codec == 'h265'
        self.codec = av.CodecContext.create('libx265' if hevc else 'libx264', 'w')
        self.codec.width, self.codec.height = size
        self.codec.pix_fmt = 'yuv420p'
        self.codec.time_base = Fraction(1, 90000)
        self.codec.framerate = Fraction(fps)
        self.codec.thread_count = 2
        # UniGCS's Android RTP decoder mishandles separate AUD NALs (gray
        # inter-frames and repeated codec resets). Native encoders omit them.
        self.codec.options = {'preset': 'ultrafast', 'tune': 'zerolatency', 'crf': '23',
                              'x265-params' if hevc else 'x264-params':
                                  f'aud=0:repeat-headers=1:keyint={fps}:scenecut=0:bframes=0' +
                                  # Recordings can start on consecutive keyframes.
                                  (':min-keyint=1:pools=4:wpp=1:frame-threads=1:log-level=error' if hevc else '')}
        self.codec.open()

    def encode(self, image, pts, force_key=False):
        frame = av.VideoFrame.from_ndarray(image, format='rgb24')
        frame.pts = pts
        frame.time_base = self.codec.time_base
        if force_key:
            frame.pict_type = av.video.frame.PictureType.I
        packets = self.codec.encode(frame)
        if not packets:
            raise RuntimeError('Video encoder buffered a frame despite zerolatency')
        data = b''.join(bytes(p) for p in packets)
        return struct.pack('!II', len(data), int(any(p.is_keyframe for p in packets))) + data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', action='store_true', help='check optional Python dependencies')
    parser.add_argument('--simple', action='store_true', help='check only software video dependencies')
    parser.add_argument('--fd', type=int)
    parser.add_argument('--connect', type=int, help='private loopback connection from Windows camera service')
    parser.add_argument('--token', default='')
    for stream in (1, 2, 3, 4, 5):
        parser.add_argument(f'--width{stream}', type=int, default=640)
        parser.add_argument(f'--height{stream}', type=int, default=360)
        parser.add_argument(f'--codec{stream}', choices=('h264', 'h265'), default='h264')
    parser.add_argument('--fps', type=int, default=20)
    args = parser.parse_args()
    # a synthetic scene of known landmarks, in place of terrain, for geolocation tests
    landmarks = os.environ.get('CAMERA_GIMBAL_SITL_SCENE') == 'landmarks'
    terrain_mode = not args.simple and not landmarks and (args.check or bool(os.environ.get('CAMERA_APP_SITL_TERRAIN')))
    dependencies(terrain_mode)
    socket.setdefaulttimeout(10)  # also bounds mp_tile's background HTTP requests
    downloads = env_int('CAMERA_GIMBAL_SITL_TILE_THREADS', 16, 1, 64)
    radius = env_int('CAMERA_GIMBAL_SITL_PREFETCH_RADIUS', 2, 1, 4)
    env_int('CAMERA_GIMBAL_SITL_FPS', args.fps, 1, 60)
    if args.check:
        print('SITL video dependencies available' + (' (including terrain)' if terrain_mode else ''))
        return
    if (args.fd is None) == (args.connect is None):
        parser.error('exactly one of --fd and --connect is required')
    if args.connect is not None and (not 1 <= args.connect <= 65535 or len(args.token) != 32):
        parser.error('invalid private connection')
    sizes = [(args.width1, args.height1), (args.width2, args.height2),
             (args.width3, args.height3), (args.width4, args.height4), (args.width5, args.height5)]
    if landmarks:
        from landmark_scene import LandmarkScene
        scene = LandmarkScene(sizes)
    else:
        scene = Scene(sizes, downloads, radius) if terrain_mode else FixtureScene(sizes)
    frame_clock = os.environ.get('CAMERA_GIMBAL_SITL_FRAME_CLOCK') == '1'
    encoders = [Encoder(size, args.fps, getattr(args, f'codec{i+1}')) for i, size in enumerate(sizes)]
    # packaged as sitl.terrain_video on Windows, run as a script elsewhere
    if __package__:
        from .thermal_replay import ThermalReplay
    else:
        from thermal_replay import ThermalReplay
    replay = ThermalReplay.from_environment()
    if replay is not None and not terrain_mode:
        replay.show(scene)
    # as on MT11, thermal routed to video1 uses the main encoder and its codec
    swap_thermal = Encoder(sizes[1], args.fps, args.codec1) if args.codec1 != args.codec2 else encoders[1]
    try:
        connection = socket.create_connection(('127.0.0.1', args.connect)) if args.connect else socket.socket(fileno=args.fd)
        if args.connect:
            connection.sendall(args.token.encode('ascii'))
        reports_pose = isinstance(scene, Scene)  # terrain predicts the pose used for rendering
        connection.sendall(b'P' if reports_pose else b'R')
        with connection as sock, sock.makefile('rb') as requests, \
                ThreadPoolExecutor(max_workers=4, thread_name_prefix='video-encode') as pool:
            count, started = 0, time.monotonic()
            timings = []
            presentation_origin = None
            previous_swap = None
            previous_recording = False
            while True:
                line = requests.readline(4096)
                if not line:
                    break
                if not line.endswith(b'\n'):
                    raise ValueError('oversized pose request')
                frame_started = time.monotonic()
                record = json.loads(line)
                if isinstance(replay, ThermalReplay) and presentation_origin is None:
                    # SITL assigns PTS from its monotonic presentation deadline. The first
                    # request gives the origin before later requests fill the queue.
                    presentation_origin = frame_started + record['prediction_ms'] / 1000 - record['pts90k'] / 90000
                # The extra RGB encoding is needed when MT11 routes visible
                # video to the substream. Keep the RGB recording at main size.
                visible_sub = record['thermal'][1] and record.get('swap', False)
                # before the scene is drawn, so the thermal stream shows the frame served with it
                recorded = replay.frame() if record.get('raw_thermal') and replay is not None else None
                record['fov'].extend([record['fov'][0], record['fov'][0], record['fov'][1]])
                record['thermal'].extend([False, False, record['thermal'][1]])
                try:
                    valid = scene.update(record)
                except Exception as error:
                    if replay is not None:
                        replay.failed(error)
                    raise
                force_key = record.get('swap') != previous_swap
                previous_swap = record.get('swap')
                active = [True, True, visible_sub, bool(record.get('recording')),
                          bool(record.get('recording')) and record['thermal'][1]]
                scene.controls.exposure = None
                futures = []
                tracking_pixels = None
                for i in range(5):
                    pixels = scene.render(i, record, valid) if active[i] else None
                    if pixels is not None and record.get('vertical_fraction', 1) < 1:
                        import cv2
                        h, w = pixels.shape[:2]
                        ch = max(1, round(h * record['vertical_fraction']))
                        y = (h - ch) // 2
                        pixels = cv2.resize(pixels[y:y + ch], (w, h), interpolation=cv2.INTER_LINEAR)
                    if pixels is not None and record.get('rotate_180'):
                        pixels = pixels[::-1, ::-1].copy()
                    if i == 0 and record.get('combined'):
                        import cv2
                        visible, thermal = pixels, scene.render(1, record, valid)
                        h, w = pixels.shape[:2]
                        pixels = np.zeros_like(pixels)
                        for slot, source in enumerate((visible, thermal)):
                            sw, sh = w // 2, min(h, round((w // 2) * source.shape[0] / source.shape[1]))
                            y = (h - sh) // 2
                            pixels[y:y+sh, slot*sw:(slot+1)*sw] = cv2.resize(source, (sw, sh), interpolation=cv2.INTER_AREA)
                    if pixels is not None and i == (1 if visible_sub else 0):
                        import cv2
                        if record.get('tracking_frame'):
                            aspect = record['thermal_aspect'] if visible_sub else pixels.shape[1]/pixels.shape[0]
                            height = min(256, round(320/aspect))
                            tracking_pixels = cv2.resize(cv2.cvtColor(pixels, cv2.COLOR_RGB2GRAY),
                                                         (320, height), interpolation=cv2.INTER_AREA)
                        box = record.get('tracking_box', [0])
                        if box[0] in (2, 3):
                            h, w = pixels.shape[:2]
                            pixels = pixels.copy()
                            cv2.rectangle(pixels, (round(box[1]*w), round(box[2]*h)),
                                          (round(box[3]*w), round(box[4]*h)),
                                          (32, 128, 255) if box[0] == 2 else (255, 192, 32), 2)
                    if pixels is not None:
                        pixels = apply_overlay(pixels, record.get('overlays', [{}] * 5)[i])
                        if frame_clock and i < 3:
                            # Firefox latency test reads 48 bits of Unix milliseconds.
                            millis = (time.time_ns() // 1_000_000).to_bytes(6, 'big')
                            bits = np.unpackbits(np.frombuffer(millis, dtype=np.uint8))
                            pixels = pixels.copy()
                            pixels[:8, :192] = (bits.repeat(4) * 255)[:, None]
                    if i == 0:  # RGB sensor, before other streams/still captures
                        exposure = scene.controls.exposure_packet()
                    encoder = swap_thermal if i == 1 and record.get('swap') else encoders[i]
                    futures.append(pool.submit(encoder.encode, pixels, record['pts90k'],
                                               force_key or (i >= 3 and not previous_recording)) if active[i] else None)
                for future in futures:
                    sock.sendall(future.result() if future else struct.pack('!II', 0, 0))
                sock.sendall(exposure)
                if reports_pose:
                    pose = json.dumps(scene.thermal_metadata(record), allow_nan=False, separators=(',', ':')).encode()
                    sock.sendall(struct.pack('!I', len(pose)) + pose)
                if record.get('tracking_frame'):
                    if tracking_pixels is None:
                        raise RuntimeError('tracking source unavailable')
                    sock.sendall(struct.pack('!II', tracking_pixels.shape[1], tracking_pixels.shape[0]) +
                                 tracking_pixels.tobytes())
                if record.get('raw_thermal') and replay is not None:
                    # zero sizes: no recorded frame is due yet, or the recording has ended
                    if recorded is None:
                        sock.sendall(struct.pack('!II', 0, 0))
                    else:
                        raw = recorded[0].tobytes()
                        metadata = json.dumps(recorded[1], allow_nan=False, separators=(',', ':')).encode('utf-8')
                        sock.sendall(struct.pack('!II', len(raw), len(metadata)) + raw + metadata)
                elif record.get('raw_thermal'):
                    if not (terrain_mode or landmarks) or not record['thermal'][1]:
                        raise ValueError('raw terrain requested without a thermal terrain renderer')
                    raw = scene.raw_thermal(record, valid).astype('<u2', copy=False).tobytes()
                    metadata = json.dumps(scene.thermal_metadata(record), allow_nan=False, separators=(',', ':')).encode('utf-8')
                    sock.sendall(struct.pack('!II', len(raw), len(metadata)) + raw + metadata)
                # Still images use the same current scene and image controls.
                # Render each requested lens without changing the live selection.
                for lens in range(3):
                    if not record.get('capture', 0) & (1 << lens):
                        continue
                    import cv2
                    stream = 1 if lens == 2 else 0
                    photo_record = dict(record, fov=list(record['fov']))
                    photo_record['fov'][stream] = record['capture_fov'][lens]
                    pixels = scene.render(stream, photo_record, valid)
                    if record.get('rotate_180'):
                        pixels = cv2.rotate(pixels, cv2.ROTATE_180)
                    ok, jpeg = cv2.imencode('.jpg', cv2.cvtColor(pixels, cv2.COLOR_RGB2BGR))
                    if not ok:
                        raise RuntimeError('SITL photo encoding failed')
                    sock.sendall(struct.pack('!I', jpeg.size) + jpeg.tobytes())
                if recorded is not None and presentation_origin is not None:
                    replay.publish_clock(presentation_origin + record['pts90k'] / 90000)
                previous_recording = active[3]
                timings.append((time.monotonic() - frame_started) * 1000)
                count += 1
                if count >= args.fps * 10:
                    elapsed = time.monotonic() - started
                    p95, maximum = np.percentile(timings, [95, 100])
                    print(f'SITL terrain: {count / elapsed:.1f} fps, '
                          f'render/encode p95={p95:.1f} max={maximum:.1f} ms, '
                          f'{len(scene.manager.tiles) if scene.manager else 0} meshes, '
                          f'{scene.tiles.tiles_pending()} imagery pending', file=sys.stderr, flush=True)
                    count, started = 0, time.monotonic()
                    timings.clear()
    finally:
        scene.close()


if __name__ == '__main__':
    try:
        main()
    except (ImportError, ValueError, RuntimeError) as error:
        sys.exit(f'SITL video: {error}. See sitl/requirements-video.txt '
                 '(plus requirements-terrain.txt for 3D imagery) and sitl/README.md')
