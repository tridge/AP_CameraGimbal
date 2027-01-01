"""Robot keywords. Each scenario starts its own Renode process and virtual clock."""
import binascii
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import time

from memory import check_map, BudgetError

HERE = Path(__file__).resolve().parent
FIELDS = ("epoch tick now_us age_us valid_axes state faults checks enabled_axes "
          "roll pitch yaw lease integral steps prefix checksum timeout destination "
          "overflow rejected opcode clears startup").split()
COVERAGE = {base + i: 0xfeed0000 + i
            for base in (0x50000000, 0x51000000) for i in range(0, 16, 4)}
READY, FAULT, CHECKS = 2, 4, 1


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
            self.commands += ["machine Reset"]
        self.epoch += 1
        self.commands += [f"sysbus WriteDoubleWord 0x40003008 {self.epoch >> 8}"]
        self.expected = dict.fromkeys(FIELDS, 0)
        self.expected.update(epoch=self.epoch, state=READY, checks=1, startup=1, valid_axes=7)
        self.advance()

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
    p = Plan()
    p.advance(age=2000)
    p.advance(age=2001, state=FAULT, faults=1)
    p.advance()
    return [p]


def missed_deadline():
    p = Plan()
    p.advance(delay=True, state=FAULT, faults=2)
    p.advance()
    p.advance(packet(0xf1), state=CHECKS, faults=0, clears=1)
    p.advance(state=READY, checks=2)
    return [p]


def permanent_inhibit():
    p = Plan()

    def motion():
        for op, data in [(0xf0, b""), (7, b"\x14\xec"),
                         (14, struct.pack("<hh", 900, -450)), (8, b"\x01")]:
            p.advance(packet(op, data), opcode=op, rejected=p.expected["rejected"] + 1)

    motion()
    p.advance(valid=6, state=FAULT, faults=4)
    motion()
    p.advance(packet(0xf1), state=CHECKS, faults=0, clears=1)
    p.advance(state=READY, checks=2)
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


def require(actual, expected, label):
    if actual != expected:
        raise AssertionError(f"{label}: expected {expected!r}, observed {actual!r}")


def enforce_inhibit(writes):
    if writes:
        raise AssertionError(f"forbidden writes {writes}")


def simulate(plan, name, work, deadline, report):
    script = work / (name + ".resc")
    script.write_text("\n".join([f"$platform=@{HERE}/platform.repl", f"$elf=@{work}/diag.elf",
                                f"$poison=@{work}/poison.bin", f"include @{HERE}/boot.resc",
                                *plan.commands, 'python "print(\'FINISHED\')"', "quit", ""]))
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
    header = json.loads((work / "header.json").read_text())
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
                actual = dict(zip(FIELDS, struct.unpack("<24I", bytes.fromhex(value))))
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
                for k in FIELDS:
                    require(actual[k], e[k], f"{name} tick {ticks+1} {k}")
                require(tx, item["expected_tx"], f"{name} tick {ticks+1} UART bytes")
                ticks += 1
                tx = ""
    require((irqs, ticks, tx), (len(plan.ticks), len(plan.ticks), ""), "final drain")
    observed["enabled_axes"] = actual["enabled_axes"]
    observed["demands"] = [actual[key] for key in ("roll", "pitch", "yaw")]
    if name.startswith("thousand_interrupts"):
        observed.update(interrupts_after_startup=irqs - 1, ticks_after_startup=ticks - 1)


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
        for n, plan in enumerate(plans):
            simulate(plan, f"{scenario}-{n}", work, deadline, report)
        report["status"] = "pass"
    except Exception as exc:
        report["error"] = str(exc)
        raise
    finally:
        (work / (scenario + ".json")).write_text(json.dumps(report, indent=2))
