#!/usr/bin/env python3
"""Check the build identity used for numeric UniGCS camera-version replies."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class BuildVersionTest(unittest.TestCase):
    def generate(self, directory, version):
        output = Path(directory)/'build_version.h'
        env = dict(os.environ, MT11_VERSION=version, MT11_GIT_HASH='123abc')
        subprocess.run([sys.executable, str(ROOT/'tools/write_build_version.py'), str(output)],
                       env=env, check=True)
        macros = dict(line.split(' ', 2)[1:] for line in output.read_text().splitlines()
                      if line.startswith('#define '))
        self.assertEqual(json.loads(macros['CA_FIRMWARE_VERSION']), version or 'unknown')
        numeric = tuple(int(macros['CA_FIRMWARE_VERSION_'+part])
                        for part in ('MAJOR', 'MINOR', 'PATCH'))
        return output, numeric

    def test_release_and_patch_versions(self):
        with tempfile.TemporaryDirectory() as directory:
            for version, expected in [('v1.0.1', (1, 0, 1)), ('v2.7.19', (2, 7, 19)),
                                      ('v1.0', (1, 0, 0)), ('3.4.5', (3, 4, 5)),
                                      ('v255.254.253', (255, 254, 253))]:
                with self.subTest(version=version):
                    self.assertEqual(self.generate(directory, version)[1], expected)

    def test_unknown_invalid_and_overflow_do_not_spoof_or_wrap(self):
        with tempfile.TemporaryDirectory() as directory:
            for version in ('', 'unknown', 'v1', 'v-1.0.1', 'v1.2.3-rc1',
                            'v256.0.1', 'v1.256.1', 'v1.0.256', 'AP-1.0.1'):
                with self.subTest(version=version):
                    self.assertEqual(self.generate(directory, version)[1], (0, 0, 0))

    def check(self, version):
        env = dict(os.environ, MT11_VERSION=version)
        return subprocess.run([sys.executable, str(ROOT/'tools/write_build_version.py'), '--check-package'],
                              env=env, capture_output=True, text=True)

    def test_package_needs_a_version_ardupilot_accepts(self):
        for version in ('', 'unknown', 'v0.0', 'v0.0.0', 'v256.0', 'v1.2.3-rc1', '1.0.1', 'dev'):
            with self.subTest(version=version):
                result = self.check(version)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('MT11_VERSION=vX.Y.Z', result.stderr)
        for version, warns in (('v1.0', False), ('v0.2.1', False), ('v0.2.0', True), ('v0.0.1', True), ('v255.255.255', False)):
            with self.subTest(version=version), tempfile.TemporaryDirectory() as directory:
                result = self.check(version)
                self.assertEqual((result.returncode, 'old' in result.stderr), (0, warns))
                # AP_Mount_Siyi::process_packet: patch, minor and major byte. All zero is "not known yet".
                major, minor, patch = self.generate(directory, version)[1]
                reply = bytes((patch, minor, major, 0))
                self.assertTrue(reply[2] or reply[1] or reply[0])
                self.assertEqual((reply[2] << 16 | reply[1] << 8 | reply[0]) < (0 << 16 | 2 << 8 | 1), warns)

    def test_developer_build_says_what_is_missing(self):
        with tempfile.TemporaryDirectory() as directory:
            for version, warns in (('', True), ('v1.2.3', False)):
                result = subprocess.run([sys.executable, str(ROOT/'tools/write_build_version.py'), directory + '/v.h'],
                                        env=dict(os.environ, MT11_VERSION=version), capture_output=True, text=True)
                self.assertEqual((result.returncode, 'will not become healthy' in result.stderr), (0, warns))

    def test_every_camera_package_checks_first(self):
        with tempfile.TemporaryDirectory() as directory:
            repo = Path(directory)
            for name in ('Makefile', 'tools', 'include/apcam/targets.mk'):
                (repo/name).parent.mkdir(parents=True, exist_ok=True)
                (repo/name).symlink_to(ROOT/name)
            (repo/'build').mkdir()
            (repo/'build/environment.mk').touch()
            for target in ('a8', 'mt11', 'zr10', 'zt30', 'z1mini', 'release'):
                with self.subTest(target=target):
                    result = subprocess.run(['make', '-C', directory, target, 'MT11_VERSION='], capture_output=True, text=True)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn('Cannot package a camera build', result.stderr)
                    self.assertEqual([p.name for p in (repo/'build').iterdir()], ['environment.mk'])

    def test_same_identity_preserves_header_mtime(self):
        with tempfile.TemporaryDirectory() as directory:
            output, _ = self.generate(directory, 'v1.0.1')
            os.utime(output, ns=(1_000_000_000, 1_000_000_000))
            self.generate(directory, 'v1.0.1')
            self.assertEqual(output.stat().st_mtime_ns, 1_000_000_000)
            _, numeric = self.generate(directory, 'v1.0.2')
            self.assertEqual(numeric, (1, 0, 2))
            self.assertNotEqual(output.stat().st_mtime_ns, 1_000_000_000)


if __name__ == '__main__':
    unittest.main()
