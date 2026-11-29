"""A synthetic scene of ground landmarks at known positions, for checking image geolocation.

The renderer draws each landmark where a camera with a deliberate optical error
(mount trim and focal scale) would see it, while the reported telemetry stays
nominal. A test finds the landmarks in the decoded pixels and projects them
back with the emitted metadata alone. Needs only numpy and OpenCV.
"""
import math
import os

import numpy as np

# landmark positions, metres north and east of ORIGIN, on flat ground at GROUND m AMSL
ORIGIN = (-35.3632610, 149.1652300)
GROUND = 600.0
LANDMARKS = ((58.0, 0.0), (45.0, -12.0), (46.0, 14.0), (72.0, -10.0), (70.0, 13.0))
EARTH = 111319.5


def rotation(roll, pitch, yaw):
    """camera forward/right/down to north/east/down, for level roll and pitch and earth yaw"""
    cr, sr, cp, sp, cy, sy = (math.cos(roll), math.sin(roll), math.cos(pitch), math.sin(pitch),
                              math.cos(yaw), math.sin(yaw))
    return np.array([[cy*cp, cy*sp*sr - sy*cr, cy*sp*cr + sy*sr],
                     [sy*cp, sy*sp*sr + cy*cr, sy*sp*cr - cy*sr],
                     [-sp, cp*sr, cp*cr]])


def rotation_vector(vector):
    """rotation matrix of a rotation vector, radians"""
    angle = float(np.linalg.norm(vector))
    if angle < 1e-12:
        return np.eye(3)
    x, y, z = np.asarray(vector) / angle
    k = np.array([[0, -z, y], [z, 0, -x], [-y, x, 0]])
    return np.eye(3) + math.sin(angle) * k + (1 - math.cos(angle)) * k @ k


def optical_errors(text=None):
    """{'rgb': (roll, tilt, pan deg, focal scale), 'thermal': ...} from CAMERA_GIMBAL_SITL_OPTICAL_ERROR"""
    text = os.environ.get('CAMERA_GIMBAL_SITL_OPTICAL_ERROR', '') if text is None else text
    errors = {}
    for item in filter(None, text.split(';')):
        name, values = item.split(':')
        roll, tilt, pan, focal = (float(v) for v in values.split(','))
        if name not in ('rgb', 'thermal'):
            raise ValueError('optical error lens must be rgb or thermal')
        errors[name] = (roll, tilt, pan, focal)
    return errors


def camera_from_telemetry(telemetry):
    """(north, east, height above ground) of the camera and its reported rotation, or None"""
    position, vehicle, gimbal = (telemetry.get(k) for k in ('position', 'vehicle_attitude', 'gimbal_attitude'))
    if not position or not vehicle or not gimbal:
        return None
    lat, lon = position['lat_e7'] * 1e-7, position['lon_e7'] * 1e-7
    north = (lat - ORIGIN[0]) * EARTH
    east = (lon - ORIGIN[1]) * EARTH * math.cos(math.radians(ORIGIN[0]))
    centre = np.array([north, east, position['alt_amsl_m'] - GROUND])
    return centre, rotation(gimbal['roll_rad'], gimbal['pitch_rad'], vehicle['yaw_rad'] + gimbal['yaw_rad'])


def project(centre, camera, hfov, sensor_aspect, width, height):
    """pixel positions (x, y) of the landmarks, None for one behind the camera"""
    half = math.tan(math.radians(hfov) / 2)
    pixels = []
    for north, east in LANDMARKS:
        ray = camera.T @ np.array([north - centre[0], east - centre[1], centre[2]])
        if ray[0] <= 0:
            pixels.append(None)
            continue
        x = ray[1] / ray[0] / half
        y = ray[2] / ray[0] / (half / sensor_aspect)
        pixels.append(((x + 1) / 2 * width - 0.5, (y + 1) / 2 * height - 0.5))
    return pixels


def ground_point(pixel, centre, camera, hfov, sensor_aspect, width, height):
    """(north, east) where the ray through a pixel meets the ground, or None"""
    half = math.tan(math.radians(hfov) / 2)
    x = (pixel[0] + 0.5) / width * 2 - 1
    y = (pixel[1] + 0.5) / height * 2 - 1
    ray = camera @ np.array([1.0, x * half, y * half / sensor_aspect])
    if ray[2] <= 1e-6:
        return None
    scale = centre[2] / ray[2]
    return centre[0] + ray[0] * scale, centre[1] + ray[1] * scale


def true_camera(camera, hfov, error):
    """the rotation and field of view the pixels are drawn with, given the lens's optical error"""
    if not error:
        return camera, hfov
    roll, tilt, pan, focal = error
    actual = camera @ rotation_vector(np.radians([roll, tilt, pan]))
    return actual, math.degrees(2 * math.atan(math.tan(math.radians(hfov) / 2) / focal))


class LandmarkScene:
    """stands in for the terrain scene in terrain_video.py"""
    def __init__(self, sizes):
        from image_controls import ImageControls
        from types import SimpleNamespace
        self.sizes = sizes
        self.controls = ImageControls()
        self.manager = None
        self.tiles = SimpleNamespace(tiles_pending=lambda: 0)
        self.errors = optical_errors()

    def update(self, record):
        self.pose = camera_from_telemetry(record)
        return self.pose is not None

    def _draw(self, image, value, radius, thermal, hfov, sensor_aspect):
        import cv2
        if self.pose is None:
            return
        centre, camera = self.pose
        # each draw sets the complete pose and intrinsics of its own lens from the reported pose
        camera, hfov = true_camera(camera, hfov, self.errors.get('thermal' if thermal else 'rgb'))
        height, width = image.shape[:2]
        for pixel in project(centre, camera, hfov, sensor_aspect, width, height):
            if pixel is not None and -50 < pixel[0] < width + 50 and -50 < pixel[1] < height + 50:
                cv2.circle(image, (int(round(pixel[0] * 16)), int(round(pixel[1] * 16))), radius * 16,
                           value, -1, cv2.LINE_AA, 4)

    def render(self, stream, record, valid):
        width, height = self.sizes[stream]
        thermal = record['thermal'][stream]
        image = np.full((height, width, 3), 48, np.uint8)
        # the thermal sensor is 5:4 and stretched to the encoded size
        aspect = record.get('thermal_aspect', width / height) if thermal else width / height
        if valid:
            self._draw(image, (255, 255, 255), max(3, width // 160), thermal, record['fov'][stream], aspect)
        self.controls.apply(image, record.get('image', {}), thermal)  # for the exposure report only
        return image

    def raw_thermal(self, record, valid, hfov=None):
        image = np.full((512, 640), round((20 + 273.15) * 64), np.uint16)
        if valid:
            self._draw(image, int(round((80 + 273.15) * 64)), 3, True,
                       record['fov'][1] if hfov is None else hfov, 640 / 512)
        return image

    def thermal_metadata(self, record):
        # the reported, nominal pose: never the pose the pixels were drawn with
        keys = ('schema', 'pts90k', 'utc_us', 'position', 'velocity', 'vehicle_attitude', 'gimbal_attitude',
                'heading_rad', 'zoom', 'hfov_deg')
        result = {key: record.get(key) for key in keys}
        result['schema'] = 'apcg.telemetry.v1'
        result['hfov_deg'] = record['fov'][1]
        return result

    def close(self):
        pass
