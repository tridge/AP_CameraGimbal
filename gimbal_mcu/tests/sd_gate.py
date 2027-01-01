"""microSD install gate. Runs every case in its own process, then lists what is unproven.

Exit status 1 means a test failed. Exit status 2 means all tests passed and the release is
still blocked. It never returns 0 while BLOCKED has an entry.
"""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1] / "tools"
MODULES = ("test_mcu_update_sim", "test_a8_original")

# Each edit removes one safety rule from a8_loader_protocol.py. The named test must fail.
MUTATIONS = (
    ("sp + LOADER_POP > SRAM_PROVEN_END", "False", "StackPointer"),
    ("self.next_block >= self.blocks or APP_LINK_ADDR + offset + BLOCK > SAVED_PAGES", "False",
     "Bounds.test_guard_keeps_the_largest_image_inside_the_window"),
    ("self.next_block != self.blocks", "False", "Bounds.test_guard_refuses_early_finish"),
    ("range(self.ATTEMPTS)", "range(1000)", "Install.test_silent_loader_ends_the_transfer"),
)

BLOCKED = (
    "one-card install of both processors: NOT POSSIBLE on a stock A8. The factory loader never "
    "uses UART5 (tested), so the gimbal MCU needs one USB step",
    "USB step: no real transport exists, and no replacement MCU image has run on hardware",
    "camera power and link while the MCU is in its loader: needs a bench measurement",
    "physical RAM size, USB re-enumeration and power-loss behavior of real flash: bench only",
)


def run(name, tools=TOOLS):
    result = subprocess.run([sys.executable, "-B", "-m", "unittest", name], cwd=tools,
                            capture_output=True, text=True, timeout=300)
    complete = "\nRan 0 tests" not in result.stderr and "skipped" not in result.stderr
    return result.returncode == 0 and complete, result.stderr


def mutated(mutation):
    old, new, test = mutation
    with tempfile.TemporaryDirectory() as directory:
        tools = Path(directory) / "tools"
        shutil.copytree(TOOLS, tools, ignore=shutil.ignore_patterns("__pycache__"))
        source = tools / "a8_loader_protocol.py"
        text = source.read_text()
        if text.count(old) != 1:
            return False, f"mutation no longer applies: {old}"
        source.write_text(text.replace(old, new))
        passed, output = run(f"test_a8_original.{test}", tools)
        caught = not passed and "FAILED (failures=" in output
        return caught, output if not caught else ""


def main():
    if not os.path.isfile(os.environ.get("A8_MCU_IMAGE", "")):
        print("gimbal-mcu-sd-test: FAIL, nothing was run. Set A8_MCU_IMAGE to the absolute path "
              "of the captured 512 KiB controller image")
        return 1
    sys.path.insert(0, str(TOOLS))
    suite = unittest.defaultTestLoader.loadTestsFromNames(MODULES)
    names = [test.id() for module in suite for group in module for test in group]
    with ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
        jobs = [(name, pool.submit(run, name)) for name in names]
        jobs += [(f"rule removed, {m[2]} fails", pool.submit(mutated, m)) for m in MUTATIONS]
        results = [(name, *job.result()) for name, job in jobs]
    failed = 0
    for name, passed, output in results:
        print("PASS" if passed else "FAIL", name)
        if not passed:
            failed += 1
            print(output)
    print(f"{len(results) - failed} of {len(results)} checks passed")
    if failed:
        return 1
    print("gimbal-mcu-sd-test: BLOCKED")
    for reason in BLOCKED:
        print("  " + reason)
    return 2


if __name__ == "__main__":
    sys.exit(main())
