"""Host and optional Pieter van Goor Python reference tests."""
import contextlib
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest

MCU = Path(__file__).resolve().parents[1] / "gimbal_mcu"
REFERENCE = os.environ.get("GIMBAL_PYTHON_ESTIMATOR")


class EncoderAttitudeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = tempfile.TemporaryDirectory()
        cls.addClassCleanup(work.cleanup)
        cls.binary = Path(work.name) / "encoder_attitude"
        cls.delay = Path(work.name) / "encoder_attitude_delay"
        flags = [
            "c++", "-std=gnu++17", "-O3", "-ffp-contract=off", "-fno-math-errno",
            "-fno-exceptions", "-fno-rtti", "-Wall", "-Wextra", "-Werror",
            "-Wdouble-promotion", "-I", MCU / "core",
            MCU / "core/encoder_attitude.cpp",
        ]
        for source, output in [("test_encoder_attitude.cpp", cls.binary),
                               ("encoder_attitude_delay.cpp", cls.delay)]:
            subprocess.run([*flags, MCU / "tests" / source, "-o", output], check=True)

    def test_estimation_and_transport_delay(self):
        subprocess.run([self.delay], check=True)

    def test_geometry_timing_bias_and_trace(self):
        subprocess.run([self.binary], check=True)

    @unittest.skipUnless(REFERENCE, "set GIMBAL_PYTHON_ESTIMATOR to the Estimator directory")
    def test_python_trace(self):
        # The supplied module runs its example at import, printing 10,000 rows.
        sys.path.insert(0, REFERENCE)
        try:
            with open(os.devnull, "w") as sink, contextlib.redirect_stdout(sink):
                ref = runpy.run_path(str(Path(REFERENCE) / "gimbal_attitude.py"))
        finally:
            sys.path.pop(0)
        matrix, vector = ref["rotmat"].Matrix3, ref["rotmat"].Vector3
        observer = ref["AttitudeEstimator"](matrix(), vector())
        observer.update_meas(matrix())
        rows = subprocess.check_output([self.binary, "--trace"], text=True).splitlines()
        self.assertEqual(len(rows), 200)
        for i, line in enumerate(rows, 1):
            observer.integrate(vector(0.15, -0.1, 0.2), 0.1)
            if i % 2 == 0:
                m = matrix()
                m.from_euler(0.01 * i, -0.005 * i, 0.018 * i)
                observer.update_meas(m)
            expected = [x for v in (observer.R.a, observer.R.b, observer.R.c, observer.bias)
                        for x in (v.x, v.y, v.z)]
            actual = list(map(float, line.split()))
            self.assertEqual(len(actual), len(expected))
            for x, y in zip(actual, expected):
                self.assertAlmostEqual(x, y, delta=2e-6, msg=f"step {i}")


if __name__ == "__main__":
    unittest.main()
