"""Check a linked Cortex-M image against a board's declared resources.

Flash counts the loaded bytes of every segment, including vectors, constants and
the initial image of .data. RAM counts the run-time size of every segment once, then
adds the worst call path, the interrupt stack reserve and the board's own reserve.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys


class ResourceError(Exception):
    """The image cannot be assessed. Never treated as a pass."""


def output(*argv):
    return subprocess.run([str(a) for a in argv], check=True, capture_output=True, text=True).stdout


def memory_use(readelf, elf, board):
    """Return bytes used per region from the program headers."""
    used = {"flash": 0, "ram": 0}
    spans = {name: range(board[name]["origin"], board[name]["origin"] + board[name]["length"])
             for name in used}
    segments = 0
    for line in output(readelf, "-lW", elf).splitlines():
        match = re.match(r"\s*LOAD\s+0x\w+ (0x\w+) (0x\w+) (0x\w+) (0x\w+) ", line)
        if not match:
            continue
        virtual, physical, file_size, memory_size = (int(value, 16) for value in match.groups())
        if not memory_size:
            continue
        segments += 1
        if file_size:
            if physical not in spans["flash"]:
                raise ResourceError(f"loaded segment at {physical:#x} is outside flash")
            used["flash"] += file_size
        if virtual in spans["ram"]:
            used["ram"] += memory_size
        elif virtual not in spans["flash"]:
            raise ResourceError(f"segment at {virtual:#x} is outside every region")
    if not segments:
        raise ResourceError("no loadable segments")
    return used


def worst_stack(call_graphs, entry, external):
    """Deepest path in bytes from GCC -fcallgraph-info=su output."""
    size, calls = {}, {}
    for path in call_graphs:
        for line in Path(path).read_text().splitlines():
            if line.startswith("node:"):
                title = re.search(r'title: "([^"]+)"', line)[1]
                frame = re.search(r"\\n(\d+) bytes \(([^)]+)\)", line)
                if frame:
                    if frame[2] != "static":
                        raise ResourceError(f"{title} has a {frame[2]} stack frame")
                    size[title] = int(frame[1])
            elif line.startswith("edge:"):
                source, target = re.search(r'sourcename: "([^"]+)" targetname: "([^"]+)"', line).groups()
                calls.setdefault(source, set()).add(target)

    def depth(name, active):
        if name in active:
            raise ResourceError(f"recursion through {name}")
        if name not in size:
            if name in external:
                return external[name]
            raise ResourceError(f"unknown stack use of {name}")
        return size[name] + max((depth(called, active | {name}) for called in calls.get(name, ())), default=0)

    return depth(entry, frozenset())


def assess(board, used, stack_bytes, tick_us):
    """Compare measurements with limits. A missing measurement is unverified, never a pass."""
    ram_total = None if stack_bytes is None else used["ram"] + stack_bytes + board["stack"]["interrupt_reserve"]
    timing = board["timing"]
    rows = (
        ("flash", used["flash"], board["flash"]["length"] - board["flash"]["reserved"], "bytes"),
        ("ram", ram_total, board["ram"]["length"] - board["ram"]["reserved"], "bytes"),
        ("thread_stack", stack_bytes, board["stack"]["thread_limit"], "bytes"),
        ("maximum_tick", tick_us, timing["period_us"] - timing["reserved_us"], "us"),
    )
    return [{"name": name, "used": value, "limit": limit, "unit": unit, "provenance": board["provenance"],
             "status": "unverified" if value is None else "pass" if value <= limit else "fail"}
            for name, value, limit, unit in rows]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("board", type=Path, help="resources.json")
    parser.add_argument("elf", type=Path)
    parser.add_argument("call_graphs", type=Path, nargs="+", help=".ci files from -fcallgraph-info=su")
    parser.add_argument("--entry", default="Reset_Handler")
    parser.add_argument("--readelf", default="arm-none-eabi-readelf")
    parser.add_argument("--tick-us", type=float, help="longest tick measured on the target")
    args = parser.parse_args()
    board = json.loads(args.board.read_text())
    try:
        rows = assess(board, memory_use(args.readelf, args.elf, board),
                      worst_stack(args.call_graphs, args.entry, board["external_stack_bytes"]), args.tick_us)
    except ResourceError as error:
        print(json.dumps({"status": "fail", "reason": str(error)}))
        return 1
    print(json.dumps(rows, indent=1))
    return any(row["status"] == "fail" for row in rows)


if __name__ == "__main__":
    sys.exit(main())
