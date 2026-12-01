#!/usr/bin/env python3
"""Check how the thermal replay reads a telemetry log and sets its clock."""
from fractions import Fraction
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

from replay_thermal_detect import Gcs, Telemetry, first_frame, replay_clock
from thermal_replay import RecordedVideo, ThermalReplay
from pymavlink.dialects.v20 import ardupilotmega as dialect

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'tools'))
from video_to_ts import TransportWriter
import thermal_to_video as thermal


def position(stamp, system, lat, lon, component=1):
    encoder = dialect.MAVLink(None, srcSystem=system, srcComponent=component)
    message = encoder.global_position_int_encode(0, lat, lon, 0, 0, 0, 0, 0, 0)
    return struct.pack('>Q', round(stamp * 1e6)) + message.pack(encoder, force_mavlink1=True)


class Logs(unittest.TestCase):
    def load(self, data, positions, offset=None, camera=None):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)/'flight.tlog'
            path.write_bytes(data)
            return Telemetry(path, offset, positions, camera)

    def test_bad_position_checksum(self):
        good = position(1000, 2, 10, 20)
        bad = bytearray(position(1000, 1, 12, 24))
        bad[-1] ^= 1
        flight = self.load(bytes(bad) + good, [(1000, 12, 24)], offset=0)
        self.assertEqual((flight.system, flight.packets), (2, [good[8:]]))

    def test_camera_selection(self):
        autopilot = position(1000, 1, 10, 20)
        data = autopilot
        for component in (100, 101, 154, 171):
            encoder = dialect.MAVLink(None, srcSystem=1, srcComponent=component)
            fov = encoder.camera_fov_status_encode(0, 0, 0, 0, 0, 0, 0, [1, 0, 0, 0], 30, 20)
            data += struct.pack('>Q', 1000000000) + fov.pack(encoder)
        with self.assertRaisesRegex(SystemExit, '--camera-component-id'):
            self.load(data, [], offset=0)
        flight = self.load(data, [], offset=0, camera=101)
        self.assertEqual((flight.camera, flight.fov), (101, True))
        self.assertEqual([packet[6] for packet in flight.packets[1:]], [101, 171])
        self.assertEqual(flight.packets[0], autopilot[8:])
        self.assertFalse(self.load(data, [], offset=0, camera=102).fov)

    def test_offset_ignores_repeated_positions(self):
        # parked for 100 s, then moving, on a clock 5 s ahead of the recording's
        log = b''.join(position(1005 + i, 1, 10, 20) for i in range(100))
        log += b''.join(position(1105 + i, 1, 11 + i, 20) for i in range(20))
        frames = [(1000 + i, 10, 20) for i in range(10)] + [(1100 + i, 11 + i, 20) for i in range(20)]
        self.assertAlmostEqual(self.load(log, frames).offset, 5)

    def test_system_is_the_one_with_the_positions(self):
        log = b''.join(position(1000 + i, 1, 10 + i, 20) for i in range(15))
        log += b''.join(position(1000 + i / 10, 2, 99 + i, 99) for i in range(40))
        flight = self.load(log, [(1000 + i, 10 + i, 20) for i in range(15)])
        self.assertEqual((flight.system, len(flight.packets)), (1, 15))

    def test_clock_agreement_selects_vehicle_with_duplicate_fixes(self):
        frames = [(1000 + i, 10 + i, 20) for i in range(20)]
        log = b''.join(position(utc + 5 + delay, 1, lat, lon)
                       for utc, lat, lon in frames[:12] for delay in (0, .02))
        log += b''.join(position(utc + 2*i, 2, lat, lon) for i, (utc, lat, lon) in enumerate(frames))
        for offset in (None, 5):
            flight = self.load(log, frames, offset)
            self.assertEqual((flight.system, flight.offset), (1, 5))

    def test_mixed_link_sequences(self):
        encoder = dialect.MAVLink(None, srcSystem=1, srcComponent=100)
        parser = dialect.MAVLink(None)
        gcs = Gcs('127.0.0.1:14550', resequence=True)
        self.addCleanup(gcs.socket.close)
        for component, seq, version1, expected in (
                (100, 255, True, 255), (100, 42, False, 0), (1, 82, False, 82), (100, 98, True, 1)):
            encoder.seq, encoder.srcComponent = seq, component
            heartbeat = encoder.heartbeat_encode(2, 3, 0, 0, 0)
            packet = heartbeat.pack(encoder, force_mavlink1=version1)
            decoded = parser.decode(bytearray(gcs._resequence(packet)))
            self.assertEqual((decoded.get_srcComponent(), decoded.get_seq()), (component, expected))

    def test_udp_send_failure(self):
        encoder = dialect.MAVLink(None, srcSystem=1, srcComponent=100)
        heartbeat = encoder.heartbeat_encode(2, 3, 0, 0, 0)
        gcs = Gcs('127.0.0.1:14550', resequence=True)
        self.addCleanup(gcs.socket.close)
        with patch.object(gcs, 'socket') as udp:
            udp.send.side_effect = [10, BlockingIOError(), 10]
            for seq in (200, 201, 202):
                encoder.seq = seq
                gcs.send(heartbeat.pack(encoder))
            numbers = [call.args[0][4] for call in udp.send.call_args_list]
            self.assertEqual(numbers, [200, 201, 201])

    def test_signed_log_and_live_sequences(self):
        encoder = dialect.MAVLink(None, srcSystem=1, srcComponent=154)
        encoder.signing.secret_key = bytes(range(32))
        parser = dialect.MAVLink(None)
        gcs = Gcs('127.0.0.1:14550', resequence=True)
        self.addCleanup(gcs.socket.close)
        for seq, signed, expected in ((254, True, 254), (80, False, 255), (43, True, 0)):
            encoder.seq = seq
            encoder.signing.sign_outgoing = signed
            heartbeat = encoder.heartbeat_encode(26, 8, 0, 0, 0)
            packet = heartbeat.pack(encoder)
            replayed = gcs._resequence(packet)
            self.assertEqual(len(replayed), len(packet) - (13 if signed else 0))
            self.assertEqual(replayed[2] & 1, 0)
            decoded = parser.decode(bytearray(replayed))
            self.assertEqual(decoded.get_seq(), expected)
            self.assertEqual(decoded.to_dict(), heartbeat.to_dict())

    def test_truncated_and_unmatched_logs(self):
        log = b''.join(position(1000 + i, 1, 10 + i, 20) for i in range(15))
        flight = self.load(log + position(1015, 1, 25, 20)[:-5], [], offset=0)
        self.assertEqual(len(flight.packets), 15)
        with self.assertRaises(SystemExit):
            self.load(log, [(1000 + i, 50 + i, 20) for i in range(15)])

    def test_frames_with_one_position_are_one_match(self):
        # nine positions matched, one of them by twenty frames: too few to set the clock by
        log = b''.join(position(1000 + i, 1, 10 + i, 20) for i in range(9))
        frames = [(1000 + i, 10 + i, 20) for i in range(9)] + [(1008 + i / 100, 18, 20) for i in range(20)]
        with self.assertRaises(SystemExit):
            self.load(log, frames)

    def test_matches_that_disagree_do_not_set_the_clock(self):
        # the same places passed at unrelated times
        log = b''.join(position(1000 + i, 1, 10 + i, 20) for i in range(20))
        frames = [(1000 + 7 * i % 20, 10 + i, 20) for i in range(20)]
        with self.assertRaises(SystemExit):
            self.load(log, frames)

    def test_packets_are_played_once_in_order(self):
        flight = self.load(b''.join(position(1000 + i, 1, 10 + i, 20) for i in range(15)), [], offset=0)
        flight.begin(1005)
        self.assertEqual(len(flight.due(1005.5)), 1)
        self.assertEqual(len(flight.due(1004)), 0)
        self.assertEqual(len(flight.due(1008.5)), 3)

    def test_given_offset_keeps_the_vehicle_with_the_positions(self):
        log = b''.join(position(1000 + i, 1, 10 + i, 20) for i in range(15))
        log += b''.join(position(1000 + i / 10, 2, 99 + i, 99) for i in range(40))
        flight = self.load(log, [(1000 + i, 10 + i, 20) for i in range(15)], offset=3)
        self.assertEqual((flight.system, flight.offset, flight.times[0]), (1, 3, 997))
        # and with only a few of them
        flight = self.load(log, [(1000 + i, 10 + i, 20) for i in range(3)], offset=3)
        self.assertEqual(flight.system, 1)

    def test_damage_and_a_short_last_packet(self):
        log = b''.join(position(1000 + i, 1, 10 + i, 20) for i in range(15))
        short = struct.pack('>Q', 1015000000) + bytes([0xFE, 2, 0, 1, 1, 42, 0, 0, 0, 0])
        flight = self.load(log + short, [], offset=0)
        self.assertEqual((len(flight.packets), flight.damaged), (16, None))
        flight = self.load(log + bytes(40) + log, [], offset=0)
        self.assertEqual((len(flight.packets), flight.damaged), (15, len(log)))


class Playback(unittest.TestCase):
    def test_recorded_video(self):
        import av
        import numpy as np
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)/'visible.ts'
            with path.open('wb') as out:
                writer = TransportWriter(out, 'h264')
                codec = av.CodecContext.create('libx264', 'w')
                codec.width, codec.height, codec.pix_fmt = 64, 48, 'yuv420p'
                codec.time_base = Fraction(1, 10)
                codec.options = {'preset': 'ultrafast', 'x264-params': 'keyint=20:scenecut=0:bframes=2'}
                packets = []
                for i in range(80):
                    pixels = np.full((48, 64, 3), 30 + i * 2, dtype=np.uint8)
                    frame = av.VideoFrame.from_ndarray(pixels, format='rgb24')
                    frame.pts = i
                    packets.extend(codec.encode(frame))
                for packet in packets + codec.encode():
                    utc = 100000000 + packet.pts * 100000
                    if packet.pts >= 3:
                        utc += 40000  # clock correction on a frame sent before the preceding B-frames
                    klv = thermal.misb_klv({'utc_us': utc}, 24)
                    writer.write(bytes(packet), 90000 + packet.pts * 9000, 90000 + packet.dts * 9000, packet.is_keyframe, klv)
            replay = Mock()
            video = RecordedVideo(path, replay)
            try:
                self.assertAlmostEqual(video.first_utc, 100)
                for dt, index in ((0, 0), (.15, 1), (.32, 2), (.35, 3), (6.15, 61), (.05, 0),
                                  (-.1, None), (7.95, 79), (8.1, None), (20, None), (3.35, 33)):
                    replay.utc.return_value = 100 + dt
                    pixels = video.at(0)
                    if index is not None:
                        self.assertAlmostEqual(video.shown, 100 + index / 10 + (.04 if index >= 3 else 0))
                        self.assertAlmostEqual(pixels.mean(), 30 + index * 2, delta=3)
                    else:
                        self.assertFalse(pixels.any())
            finally:
                video.close()

    def test_first_frame(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)/'thermal.mkv'
            with path.open('wb') as out:
                # first_frame only demuxes the per-frame metadata.
                out.write(thermal.matroska_header(b'', 100000000, 400))
                for i in range(4):
                    meta = {'utc_us': 100000000 + i * 100000,
                            'position': {'lat_e7': i, 'lon_e7': 9, 'age_ms': 50}}
                    out.write(thermal.matroska_frame(b'0', {'telemetry': meta}, 1000 + i * 100))
            utc, count, length, positions = first_frame(path, .15, rgb=True, tlog=True, whole=True)
            self.assertAlmostEqual(utc, 100.2)
            self.assertEqual((count, length), (4, .3))
            self.assertEqual(len(positions), 4)
            self.assertAlmostEqual(positions[-1][0], 100.25)
            self.assertEqual(positions[-1][1:], (3, 9))
            self.assertEqual(first_frame(path, .15, rgb=True, tlog=False, whole=False)[1], 3)

    def test_presentation_clock(self):
        with tempfile.TemporaryDirectory() as directory, patch('time.monotonic') as now:
            path = Path(directory)/'clock'
            replay = ThermalReplay.__new__(ThermalReplay)
            replay.clock, replay.presentations = str(path), []
            self.assertIsNone(replay_clock(path, 2))
            now.return_value = 10
            for i in range(3):
                replay.served = 100 + i, 10, 1
                replay.publish_clock(10.25 + i / 2)
            self.assertIsNone(replay_clock(path, 2))
            now.return_value = 11
            self.assertEqual(replay_clock(path, 2), 101.5)
            now.return_value = 15
            self.assertEqual(replay_clock(path, 2), 103)
            replay.served = 104, 12, 1
            replay.publish_clock(14)
            self.assertEqual(replay_clock(path, 2), 104)


if __name__ == '__main__':
    unittest.main()
