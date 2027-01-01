"""Cycle estimate for the whole pointing tick, with a simple flash model. usage: timing.py IMAGE.elf OBJDUMP
Cortex-M4F timings per ARM DDI0439 (taken branch 1+2, loads 2 or pipelined 1, VMLA 3, VDIV and VSQRT 14).
Flash at 144 MHz: 4 wait states, 16-byte lines (registers.h FLASH_AC 0x94). Three cases: no waits, instruction cache of
1 KiB (2-way LRU assumed), and no cache but sequential prefetch. Literal loads from flash always pay the wait states."""
import re, struct, subprocess, sys, random
from unicorn import *
from unicorn.arm_const import *
sys.path.insert(0, str(__import__('pathlib').Path(__file__).resolve().parents[2]))
from gimbal_mcu.tests.count_instructions import cycles
import math
image, objdump = sys.argv[1:3]; data = open(image, "rb").read()
u = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS); u.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M4); u.mem_map(0x08000000, 0x10000); u.mem_map(0x20000000, 0x4000)
o, n = struct.unpack_from("<I", data, 28)[0], struct.unpack_from("<H", data, 44)[0]
for i in range(n):
    k, at, v, _, size = struct.unpack_from("<5I", data, o + 32 * i)
    if k == 1 and size: u.mem_write(v, data[at:at + size])
u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
run = lambda *a: subprocess.run([objdump, *a, image], capture_output=True, text=True, check=True).stdout
sym = {l.split()[-1]: int(l.split()[0], 16) for l in run("-t").splitlines() if re.match(r"[0-9a-f]{8} ", l)}
text = {int(m[1], 16): m[2] for m in re.finditer(r"^\s*([0-9a-f]+):\t(.+)$", run("-d", "--no-show-raw-insn"), re.M)}
cost = {a: cycles(t) for a, t in text.items()}; lit = {a for a, t in text.items() if re.match(r"v?ldr", t) and "[pc" in t}
sizes = {}; keys = sorted(text)
for a, b in zip(keys, keys[1:]): sizes[a] = b - a
trace = []
u.hook_add(UC_HOOK_CODE, lambda _, a, s, __: trace.append(a), begin=0x08000000, end=0x0800FFEF)
cache = [[] for _ in range(32)]  # kept between calls
def model(flush):
    base = 0; miss = 0; cold = 0; seq = 0; last = None; budget = 0; taken = 0; prev = None
    if flush:
        for s in cache: s.clear()
    for a in trace:
        c = cost.get(a, 1); base += c; line = a >> 4; budget += c
        if line != last:
            s = cache[line % 32]
            if line in s: s.remove(line)
            else:
                miss += 4
                if len(s) > 1: s.pop(0)
            s.append(line)
            seq += max(0, 5 - budget) if last is not None and line == last + 1 else 4  # prefetch hides what execution covers
            last = line; budget = 0
        if a in lit: miss += 4; seq += 4
    return base, base + miss, base + seq
def call(name, *args):
    trace.clear(); u.reg_write(UC_ARM_REG_SP, sym["_stack_top"]); u.reg_write(UC_ARM_REG_LR, 0x0800FFF1)
    for r, v in zip((UC_ARM_REG_R0, UC_ARM_REG_R1), args): u.reg_write(r, v & 0xFFFFFFFF)
    u.emu_start(sym[name] | 1, 0x0800FFF0)
call("fixture_init"); rows = []
for t in range(1, int(sys.argv[3]) + 1 if len(sys.argv) > 3 else 4001):
    call("fixture_step", t, t * 2654435761); rows.append((t, len(trace), *model(True)))
for i, name in ((1, "instructions"), (2, "cycles, no waits"), (3, "cycles, 1 KiB cache, cold each tick"), (4, "cycles, prefetch only")):
    w = max(rows, key=lambda r: r[i]); ms = max(sum(r[i] for r in rows[j:j + 4]) for j in range(0, len(rows) - 3, 4))
    print(f"{name}: worst {w[i]} at tick {w[0]} (phase {w[0] % 8}), mean {sum(r[i] for r in rows) / len(rows):.0f}, worst 1 ms total {ms}; at 144 MHz {w[i] / 144:.0f} us of 250, load {100 * ms / 144000:.0f} %")
for i, name in ((2, "no waits"), (3, "cold cache"), (4, "prefetch")):
    print(f"worst us by 4 kHz phase, {name}:", [round(max(r[i] for r in rows if r[0] % 4 == p) / 144, 1) for p in range(4)])
