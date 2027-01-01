"""python3 -m gimbal_mcu.tests.review.run findings | fuzz [first seed] [count] [trace seed]
findings fails until every defect in test_findings.cpp is fixed."""
import json
import subprocess
import sys

from . import build


def main():
    task, numbers = sys.argv[1], sys.argv[2:]
    source = build.REVIEW / {"findings": "test_findings.cpp", "fuzz": "fuzz.cpp"}[task]
    failed = False
    for algorithm in build.BOARD:
        program = build.build(task, [source], algorithm, build.SANITIZED)
        done = subprocess.run([program, *numbers], capture_output=True, text=True)
        failed |= done.returncode != 0
        print(f"{algorithm}: exit {done.returncode} {done.stderr}")
        if task == "fuzz":
            print(done.stdout, end="")
            continue
        for line in done.stdout.splitlines():
            check = json.loads(line)
            if check["status"] == "fail":
                print("  {id}: {check}, expected {expected}, observed {observed}".format(**check))
    return failed


if __name__ == "__main__":
    sys.exit(main())
