"""Tests for the simulation-only A8 gimbal-MCU updater.

Covers a clean install and every failure the brief names: wrong (bad marker,
bad link address, wrong size), truncated, corrupted (byte-sum), and a
disconnect at each stage. No device and no transport are involved.
"""

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(__file__))

from a8_loader_protocol import (  # noqa: E402
    LoaderModel, NullTransport, NoTransport, validate_image, byte_sum,
    build_frame, APP_LINK_ADDR, MARKER, MARKER_OFFSET, FLASH_WINDOW_MAX,
    FRAME_START, FRAME_END, DEVICE_GIMBAL_MCU, CMD_BEGIN,
)
from mcu_update_sim import run_update, Disconnect  # noqa: E402


def make_image(size=4096, marker=True, good_vectors=True):
    img = bytearray(os.urandom(size))
    img[0:4] = (0x20010000).to_bytes(4, "little")                 # SP in proven RAM
    reset = (APP_LINK_ADDR + 0x40) | 1 if good_vectors else 0x00000000
    img[4:8] = reset.to_bytes(4, "little")
    img[MARKER_OFFSET:MARKER_OFFSET + 2] = MARKER if marker else b"\x00\x00"
    return bytes(img)


class FrameTests(unittest.TestCase):
    def test_frame_shape(self):
        f = build_frame(CMD_BEGIN, b"\x01\x02\x03\x04")
        self.assertEqual(f[0], FRAME_START)
        self.assertEqual(f[-1], FRAME_END)
        self.assertEqual(f[3], 4)                  # length = payload after cmd
        self.assertEqual(f[8], DEVICE_GIMBAL_MCU)
        self.assertEqual(f[10], CMD_BEGIN)


class TransportTests(unittest.TestCase):
    def test_null_transport_refuses(self):
        with self.assertRaises(NoTransport):
            NullTransport().send(b"anything")


class ValidationTests(unittest.TestCase):
    def test_good_image(self):
        self.assertTrue(validate_image(make_image()).ok)

    def test_bad_marker(self):
        v = validate_image(make_image(marker=False))
        self.assertFalse(v.ok)
        self.assertTrue(any("marker" in r for r in v.reasons))

    def test_bad_link_address(self):
        v = validate_image(make_image(good_vectors=False))
        self.assertFalse(v.ok)

    def test_too_big(self):
        self.assertFalse(validate_image(make_image(FLASH_WINDOW_MAX + 2)).ok)

    def test_too_small(self):
        self.assertFalse(validate_image(b"\x00" * 16).ok)


class InstallTests(unittest.TestCase):
    def test_clean_install(self):
        loader = LoaderModel()
        ok, detail = run_update(make_image(), loader, log=lambda *_: None)
        self.assertTrue(ok, detail)
        self.assertEqual(loader.committed(), "application")

    def test_wrong_image_no_write(self):
        loader = LoaderModel()
        ok, _ = run_update(make_image(marker=False), loader, log=lambda *_: None)
        self.assertFalse(ok)
        self.assertFalse(loader.ready_word_written)
        self.assertFalse(loader.active)           # never even began the transfer

    def test_truncated_image_rejected_before_write(self):
        loader = LoaderModel()
        ok, _ = run_update(make_image()[:200], loader, log=lambda *_: None)
        self.assertFalse(ok)
        self.assertEqual(len(loader.flash), 0)

    def test_corrupted_sum_rejected_at_finish(self):
        # A transport-level bit flip after validation: loader recomputes the
        # byte-sum over flash and must reject the mismatch at finish.
        img = make_image()
        loader = LoaderModel()
        from a8_loader_protocol import BLOCK, ST_OK
        self.assertEqual(loader.begin(len(img)), ST_OK)
        nb = (len(img) + BLOCK - 1) // BLOCK
        for b in range(nb):
            chunk = bytearray(img[b * BLOCK:(b + 1) * BLOCK])
            if b == 5:
                chunk[0] ^= 0xFF                  # corruption in flight
            loader.data(b, bytes(chunk))
        st = loader.finish(len(img), byte_sum(img))
        self.assertNotEqual(st, ST_OK)
        self.assertEqual(loader.committed(), "loader-recovery")

    def _disconnect(self, **kw):
        loader = LoaderModel()
        with self.assertRaises(Disconnect):
            run_update(make_image(), loader, log=lambda *_: None, **kw)
        return loader

    def test_disconnect_at_begin(self):
        loader = self._disconnect(drop_at="begin")
        self.assertEqual(loader.committed(), "loader-recovery")

    def test_disconnect_mid_data(self):
        loader = self._disconnect(drop_at="data", drop_block=3)
        self.assertFalse(loader.ready_word_written)
        self.assertEqual(loader.committed(), "loader-recovery")

    def test_disconnect_before_finish(self):
        loader = self._disconnect(drop_at="finish")
        # All blocks delivered but the ready word is not written, so a cold
        # boot stays in the loader and the host can retry. This is the benign
        # case; the UNPROVEN case is a crash AFTER the ready word is committed.
        self.assertFalse(loader.ready_word_written)
        self.assertEqual(loader.committed(), "loader-recovery")


if __name__ == "__main__":
    unittest.main()
