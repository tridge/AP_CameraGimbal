"""Robot keywords. Each scenario starts its own Renode process and virtual clock."""
import binascii
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import time

from memory import MEMORY, PROFILE, STACK_MARGIN, BudgetError, check_map, verify_identity

HERE = Path(__file__).resolve().parent
FIELDS = ("epoch tick now_us age_us valid_axes state faults checks enabled_axes drive_kinds "
          "roll pitch yaw lease_source steps missed prefix checksum timeout destination "
          "overflow rejected opcode clears startup").split()
COVERAGE = {base + i: 0xfeed0000 + i
            for base in (0x50000000, 0x51000000) for i in range(0, 16, 4)}
# core/types.h State and Fault, kept as literals so a renumbering is noticed.
CHECKS, READY, ACTIVE, FAULT = 1, 2, 3, 4
DEADLINE_MISSED, SAMPLE_STALE, AXIS_INVALID = 1 << 3, 1 << 6, 1 << 7
CLEAR = 0xf1
STARTUP_TICKS = 2  # section 4: the first tick only establishes time, the second runs the checks


def crc_packet(data):
    return data + struct.pack("<H", binascii.crc_hqx(data, 0))


def packet(opcode=13, payload=b"", seq=0x1234, reply=False, destination=46):
    # A8 v2 private link and SDK framing per sitl/gimbal_sim.py.
    inner = crc_packet(struct.pack("<2sBHHB", b"\x55\x66", 2 if reply else 1,
                                   len(payload), seq, opcode) + payload)
    head = bytes((170, 10 if reply else 8, 2, len(inner)))
    crc = 0
    for byte in head:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x8c if crc & 1 else 0)
    ids = (46, 44) if reply else (44, destination)
    return crc_packet(head + struct.pack("<BH4B", crc, seq + 1, *ids, 107, 22) + inner)


def query(seq=0x1234):
    # Fixed zero pose and rates, diagnostic sequence echo on both layers.
    return packet(seq=seq), packet(payload=bytes(12), seq=seq, reply=True)


class Plan:
    def __init__(self, cold_id=1):
        self.commands = []
        self.ticks = []
        self.writes = []
        self.epoch = cold_id * 256
        self.boot()

    def boot(self):
        if self.ticks:
            self.commands += ["SCRIBBLE", "machine Reset"]
        self.epoch += 1
        self.commands += [f"sysbus WriteDoubleWord 0x40003008 {self.epoch >> 8}"]
        self.expected = dict.fromkeys(FIELDS, 0)
        self.expected.update(epoch=self.epoch, startup=1, valid_axes=7)
        self.advance(state=CHECKS)
        self.advance(state=READY, checks=1)

    def advance(self, rx=b"", tx=b"", age=0, valid=7, delay=False, count=1, **expected):
        self.commands += [f"sysbus WriteDoubleWord 0x40003000 {age}",
                          f"sysbus WriteDoubleWord 0x40003004 {valid}"]
        if rx:
            self.commands.append('python "for b in [%s]: machine[\'sysbus.uart\'].WriteChar(b)"'
                                 % ','.join(map(str, rx)))
        if delay:
            # Mask the exception for one full period without stopping virtual time.
            self.commands += ["sysbus WriteDoubleWord 0xe000e010 5",
                              'emulation RunFor "0.001"', "sysbus WriteDoubleWord 0xe000e010 7"]
        duration = count * 1000 + (500 if not self.expected["tick"] else 0)
        self.commands.append(f'emulation RunFor "{duration / 1e6:.6f}"')
        for _ in range(count):
            e = self.expected
            e["now_us"] += 2000 if delay else 1000
            e["tick"] += 1
            e["steps"] += 1
            e.update(age_us=age, valid_axes=valid, opcode=0, prefix=0)
            e.update(expected)
            self.ticks.append(dict(expected=e.copy(), command=rx.hex() or None,
                                   expected_tx=tx.hex(), masked_periods=int(delay)))


def cold_and_warm_boot():
    first, second = Plan(), Plan(2)
    rx, tx = query()
    second.advance(rx[:11], prefix=11)
    second.boot()
    second.advance(rx[11:])
    second.advance(rx, tx)
    return [first, second]


def thousand_interrupts():
    p = Plan()
    p.advance(count=1000)
    return [p]


def every_uart_split():
    p = Plan()
    p.advance(*query())
    for i in range(1, len(query()[0])):
        rx, tx = query(0x2300 + i)
        p.advance(rx[:i], prefix=i)
        p.advance(rx[i:], tx)
    return [p]


def uart_recovery():
    p = Plan()
    rx, tx = query()
    p.advance(rx[:-1] + bytes([rx[-1] ^ 1]), checksum=1)
    p.advance(rx[:7], prefix=7)
    p.advance(count=3, prefix=7)
    p.advance(timeout=1)
    p.advance(packet(destination=47), destination=1)
    p.advance(rx * 4, overflow=1)
    p.advance()
    p.advance(rx, tx)
    return [p]


def sample_age_boundary():
    # One sample ages to the 2000 us limit. The next one is newer yet 1 us too old.
    p = Plan()
    p.advance()
    p.advance(age=1000)
    p.advance(age=2000)
    p.advance(age=2001, state=FAULT, faults=SAMPLE_STALE)
    p.advance(count=3)
    p.advance(packet(CLEAR), state=READY, faults=0, clears=1, checks=2)
    return [p]


def missed_deadline():
    p = Plan()
    p.advance(delay=True, state=FAULT, faults=DEADLINE_MISSED, missed=1)
    p.advance(count=3)
    p.advance(packet(CLEAR), state=READY, faults=0, clears=1, checks=2)
    p.advance(count=3)
    return [p]


def permanent_inhibit():
    p = Plan()

    def motion():
        for op, data in [(0xf0, b""), (7, b"\x14\xec"),
                         (14, struct.pack("<hh", 900, -450)), (8, b"\x01")]:
            p.advance(packet(op, data), opcode=op, rejected=p.expected["rejected"] + 1)

    motion()
    p.advance(valid=6, state=FAULT, faults=AXIS_INVALID)
    motion()
    p.advance(packet(CLEAR), state=READY, faults=0, clears=1, checks=2)
    motion()
    p.boot()
    motion()
    return [p]


def negative_controls():
    p = Plan()
    for addr in COVERAGE:
        p.commands.append(f"sysbus WriteDoubleWord {addr:#x} 0")
        p.writes.append([addr, 0])
    return [p]


# RAM starts as 0xa5, so the lowest changed stack word is the deepest use of the whole run.
STACK_PROBE = ('python "stack = list(bus.ReadBytes(0x20006000, 4096)); '
               "print('STACK %d' % (4096 - next(i for i, b in enumerate(stack) if b != 0xa5)))\"")


def stack_used(data):
    used = int(re.search(r"^STACK (\d+)", data, re.M)[1])
    require(0 < used <= MEMORY["stack_bytes"] - STACK_MARGIN, True, f"stack margin with {used} bytes used")
    return used


class Mismatch(AssertionError):
    def __init__(self, text, tick, fields):
        super().__init__(text)
        self.tick, self.fields = tick, fields


def require(actual, expected, label):
    if actual != expected:
        raise AssertionError(f"{label}: expected {expected!r}, observed {actual!r}")


def enforce_inhibit(writes):
    if writes:
        raise AssertionError(f"forbidden writes {writes}")


def simulate(plan, name, work, deadline, report, elf="diag.elf"):
    verify_identity(work / elf, PROFILE)
    header = json.loads((work / "header.json").read_text())
    scribble = "; ".join(f"[bus.WriteByte(a, 0xa5) for a in range({start}, {start + size})]"
                         for start, size, _ in (header["sections"][n] for n in (".data", ".bss", ".stack")))
    commands = [f'python "{scribble}"' if c == "SCRIBBLE" else c for c in plan.commands]
    script = work / (name + ".resc")
    script.write_text("\n".join([f"$platform=@{HERE}/platform.repl", f"$elf=@{work}/{elf}",
                                f"$poison=@{work}/poison.bin", f"include @{HERE}/boot.resc",
                                *commands, STACK_PROBE, 'python "print(\'FINISHED\')"', "quit", ""]))
    log = work / (name + ".log")
    trace = work / (name + ".ndjson")
    report["artifacts"] += [script.name, log.name, trace.name]
    argv = [os.environ["DIAG_RENODE"], "--disable-gui", "--plain", "--console",
            "-e", f"include @{script}"]
    with log.open("w") as stream:
        subprocess.run(argv, stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT,
                       timeout=deadline - time.monotonic(), check=True)
    data = log.read_text()
    coverage = re.findall(r"COVER (\w+) (\w+)", data)
    writes = [[{"outputs": 0x50000000, "aliases": 0x51000000}[bank] + int(off), int(value)]
              for bank, off, value in re.findall(r"(outputs|aliases): FORBIDDEN (\d+) (\d+)", data)]
    observed = dict(quantum_us=re.findall(r"QUANTUM (\d+)", data),
                    coverage=[a for a, _ in coverage], writes=writes,
                    interrupts=data.count("IRQ "), completed=data.count("TICK "))
    observed["argv"] = argv
    report["observed"][name] = observed
    require(data.count("FORBIDDEN"), len(writes), "unclassified bus writes")
    if plan.writes:
        require(writes, plan.writes, "RN-08 injected writes")
        try:
            enforce_inhibit(writes)
        except AssertionError as exc:
            require(str(exc), f"forbidden writes {plan.writes}", "write failure")
            observed["negative_control"] = str(exc)
        else:
            raise AssertionError("write checker accepted RN-08")
    else:
        enforce_inhibit(writes)
    require(re.findall(r".*(?:\[ERROR\]|\[WARNING\]|There was an error|Exception:).*", data),
            [], "Renode diagnostics")
    require((data.count("FINISHED"), data.count("Renode is quitting")), (1, 1), "shutdown")
    require(observed["quantum_us"], ["10"], "effective quantum (us)")
    observed["quantum_us"] = int(observed["quantum_us"][0])
    starts = re.findall(r"Setting initial values: PC = (0x\w+), SP = (0x\w+)", data)
    require([(int(pc, 16), int(sp, 16)) for pc, sp in starts],
            [(header["reset_vector"], header["initial_sp"])] * (1 + plan.commands.count("machine Reset")),
            "boots through vector table")
    entries = [int(t) for t in re.findall(r"INTERRUPT_BEGIN (\d+)", data)]
    commits = [int(t) for t in re.findall(r"TICK \w+ (\d+)", data)]
    require(len(entries), len(plan.ticks), "interrupt entries")
    require(len(commits), len(plan.ticks), "completed ticks")
    durations = [end - start for start, end in zip(entries, commits)]
    observed["virtual_max_tick_us"] = max(durations)
    observed["virtual_overruns"] = sum(t > 800 for t in durations)
    require(observed["virtual_overruns"], 0, "virtual deadline overruns")
    require(min(durations) >= 0, True, "virtual time order")
    require([(int(a, 16), int(v, 16)) for a, v in coverage], list(COVERAGE.items()), "monitor probes")
    events = re.findall(r"\b(IRQ|TICK|TX) (\w+)", data)
    tx = ""
    irqs = ticks = 0
    with trace.open("w") as stream:
        print(json.dumps(header), file=stream)
        for event, value in events:
            if event == "TX":
                tx += value
            elif event == "IRQ":
                require(int(value), 15, "exception number")
                irqs += 1
            else:
                require(irqs, ticks + 1, "one exception per tick")
                actual = dict(zip(FIELDS, struct.unpack("<27I", bytes.fromhex(value))))
                item = plan.ticks[ticks]
                e = item["expected"]
                sample = dict(time_us=e["now_us"] - e["age_us"], valid_axes=e["valid_axes"],
                              angle_rad=[0]*3, rate_rads=[0]*3)
                print(json.dumps(dict(**item, tick=e["tick"], now_us=e["now_us"], sample=sample,
                                      observed=actual, observed_tx=tx, virtual_irq_us=entries[ticks],
                                      virtual_tick_us=durations[ticks])), file=stream)
                if e["tick"] > 1:
                    require(entries[ticks] - entries[ticks - 1], 1000 * (1 + item["masked_periods"]),
                            f"{name} tick {ticks+1} virtual IRQ interval")
                wrong = {k: (e[k], actual[k]) for k in FIELDS if actual[k] != e[k]}
                if wrong:
                    raise Mismatch(f"{name} tick {ticks+1} (expected, observed) {wrong}", ticks + 1, wrong)
                require(tx, item["expected_tx"], f"{name} tick {ticks+1} UART bytes")
                ticks += 1
                tx = ""
    require((irqs, ticks, tx), (len(plan.ticks), len(plan.ticks), ""), "final drain")
    observed["stack_bytes"] = stack_used(data)
    observed["enabled_axes"] = actual["enabled_axes"]
    observed["demands"] = [actual[key] for key in ("roll", "pitch", "yaw")]
    if name.startswith("thousand_interrupts"):
        observed.update(interrupts_after_startup=irqs - STARTUP_TICKS, ticks_after_startup=ticks - STARTUP_TICKS)
    return re.findall(r"MEMORY (\w+)", data)


def firmware_controls(work, deadline, report):
    """Images that break the inhibit on purpose, and images for another machine."""
    observed = report["observed"]
    try:
        simulate(permanent_inhibit()[0], "mutant-arm", work, deadline, report, "mutant-arm.elf")
    except Mismatch as exc:
        # The first arm request is tick 3. Source 4 is DIAGNOSTIC, kind 1 is TORQUE.
        require((exc.tick, exc.fields), (3, dict(state=(READY, ACTIVE), enabled_axes=(0, 7),
                                                 drive_kinds=(0, 0x010101), lease_source=(0, 4))), "armed mutant")
        observed["armed_image_rejected"] = str(exc)
    else:
        raise AssertionError("RN-07 accepted an image that arms")
    try:
        simulate(Plan(), "mutant-write", work, deadline, report, "mutant-write.elf")
    except AssertionError as exc:
        require(str(exc), f"forbidden writes {[[0x50000000, 0]] * 2}", "writing mutant")
        observed["firmware_write_rejected"] = str(exc)
    else:
        raise AssertionError("an image that writes an output register was accepted")
    image = (work / "diag.elf").read_bytes()
    at = image.index(b"GMCU-ID\0")
    for name, offset, value in (("profile", 12, b"sim_a8_renode\0"), ("protocol", 8, b"\2"), ("algorithm", 32, b"stub\0")):
        path = work / f"wrong-{name}.elf"
        path.write_bytes(image[:at + offset] + value + image[at + offset + len(value):])
        try:
            simulate(Plan(), f"wrong-{name}", work, deadline, report, path.name)
        except ValueError as exc:
            require((work / f"wrong-{name}.log").exists(), False, "refused before Renode starts")
            observed[f"wrong_{name}_rejected"] = str(exc)
        else:
            raise AssertionError(f"image with the wrong {name} accepted")


def check_diagnostic(scenario):
    deadline = time.monotonic() + 59.5
    work = Path(os.environ["DIAG_WORK"])
    report = dict(artifacts=[], observed={}, status="fail")
    try:
        plans = globals()[scenario]()
        if scenario == "negative_controls":
            # Both fixtures are complete. Only the initialization image moves.
            exact = """FLASH 0x08000000 0x10000 xr
RAM 0x20000000 0x7000 rw
.vectors 0x08000000 0x40
.text 0x08000040 0xffbc
.data 0x20000000 0x4 load address 0x0800fffc
.bss 0x20000004 0x100
.retained 0x20000104 0x4
.stack 0x20006000 0x1000
"""
            limit = work / "at-limit.map"
            limit.write_text(exact)
            check_map(limit)
            path = work / "over-budget.map"
            path.write_text(exact.replace("0x0800fffc", "0x0800fffd"))
            report["artifacts"] += [limit.name, path.name]
            try:
                check_map(path)
            except BudgetError as exc:
                require(str(exc), "flash exceeds limit by 1 byte", "map failure")
                report["observed"]["map_rejection"] = str(exc)
            else:
                raise AssertionError("over-budget map accepted")
            firmware_controls(work, deadline, report)
        memory = [simulate(plan, f"{scenario}-{n}", work, deadline, report) for n, plan in enumerate(plans)]
        if scenario == "cold_and_warm_boot":
            # Every byte of the controller after the first tick, whatever RAM held before.
            # The second machine reset three ticks in, just after the partial message.
            first = [memory[0][0], memory[1][0], memory[1][3]]
            require(len(first[0]) > 400 and len(set(first)) == 1, True, "controller memory equal after each boot")
            require(first[0] != memory[0][1], True, "controller memory comparison is sensitive")
            report["observed"]["controller_bytes_compared"] = len(first[0]) // 2
        report["status"] = "pass"
    except Exception as exc:
        report["error"] = str(exc)
        raise
    finally:
        (work / (scenario + ".json")).write_text(json.dumps(report, indent=2))
