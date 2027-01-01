"""Count instructions of the stabiliser tick in the Cortex-M4F image, using Unicorn.

Usage: count_instructions.py IMAGE.elf OBJDUMP   prints one JSON line.
Instruction counts are exact for the inputs used. Cycles are an ESTIMATE from the Cortex-M4 reference manual
with zero-wait memory. Flash wait states, bus sharing and interrupts are not modelled.
"""
import json
import re
import struct
import subprocess
import sys

from unicorn import UC_ARCH_ARM, UC_HOOK_BLOCK, UC_MODE_MCLASS, UC_MODE_THUMB, Uc
from unicorn.arm_const import (UC_ARM_REG_FPEXC, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1,
                               UC_ARM_REG_SP, UC_CPU_ARM_CORTEX_M4)

STOP = 0x0800FFF0


def cycles(text):
    parts = text.split(None, 1)
    name, operands = parts[0], parts[1] if len(parts) > 1 else ""
    registers = operands.count(",") + 1
    for a, b in re.findall(r"[rs](\d+)-[rs](\d+)", operands):
        registers += int(b) - int(a)
    if name.startswith(("vdiv", "vsqrt")):
        return 14
    if name.startswith(("vldm", "vstm", "vpop", "vpush", "ldm", "stm", "pop", "push")):
        return 1 + registers + (3 if "pc" in operands else 0)
    if name.startswith(("vfma", "vmla", "vfms", "vmls", "vnm", "vfnm")):
        return 3
    if name.startswith(("ldrd", "strd")):
        return 3
    if name.startswith(("vldr", "vstr", "ldr", "str")):
        return 2
    if name.startswith(("udiv", "sdiv")):
        return 12
    if re.match(r"(b|bl|blx|bx|cb|tb)(eq|ne|cs|cc|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|z|nz|b|h)?(\.[nw])?$", name):
        return 3
    return 1


def main(image, objdump):
    data = open(image, "rb").read()
    u = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
    u.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M4)
    u.mem_map(0x08000000, 0x10000)
    u.mem_map(0x20000000, 0x4000)
    offset, count = struct.unpack_from("<I", data, 28)[0], struct.unpack_from("<H", data, 44)[0]
    for i in range(count):
        kind, at, virtual, physical, size = struct.unpack_from("<5I", data, offset + 32 * i)
        if kind == 1 and size:
            u.mem_write(virtual, data[at:at + size])
    u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
    table = subprocess.run([objdump, "-t", image], capture_output=True, text=True, check=True).stdout
    symbol = {line.split()[-1]: int(line.split()[0], 16) for line in table.splitlines() if re.match(r"[0-9a-f]{8} ", line)}
    listing = subprocess.run([objdump, "-d", "--no-show-raw-insn", image], capture_output=True, text=True, check=True).stdout
    cost = {int(m[1], 16): cycles(m[2]) for m in re.finditer(r"^\s*([0-9a-f]+):\t(.+)$", listing, re.M)}
    tally = [0, 0]

    blocks = {}

    def each(_, address, size, __):
        if (address, size) not in blocks:
            inside = [cost[a] for a in range(address, address + size, 2) if a in cost]
            blocks[address, size] = (len(inside), sum(inside))
        count, time = blocks[address, size]
        tally[0] += count
        tally[1] += time
    u.hook_add(UC_HOOK_BLOCK, each)

    def call(name, *args):
        tally[:] = [0, 0]
        u.reg_write(UC_ARM_REG_SP, symbol["_stack_top"])
        u.reg_write(UC_ARM_REG_LR, STOP | 1)
        for register, value in zip((UC_ARM_REG_R0, UC_ARM_REG_R1), args):
            u.reg_write(register, value & 0xFFFFFFFF)
        u.emu_start(symbol[name] | 1, STOP)
        if u.reg_read(UC_ARM_REG_PC) != STOP:
            raise SystemExit("the image did not return")
        return list(tally)

    call("fixture_init")
    if not u.reg_read(UC_ARM_REG_R0):
        raise SystemExit("the fixture configuration was rejected")
    state_at = symbol["fixture_output"] + 12
    ticks, states, aided = [], {}, 0
    for tick in range(1, 12001):
        ticks.append(call("fixture_step", tick, tick * 2654435761))
        state = u.mem_read(state_at, 1)[0]
        states[state] = states.get(state, 0) + 1
    worst = max(ticks)
    print(json.dumps({"ticks": len(ticks), "states": states, "worst_instructions": worst[0],
                      "mean_instructions": round(sum(t[0] for t in ticks) / len(ticks)),
                      "worst_cycles_estimate": max(t[1] for t in ticks),
                      "mean_cycles_estimate": round(sum(t[1] for t in ticks) / len(ticks)),
                      "worst_us_at_144_mhz_estimate": round(max(t[1] for t in ticks) / 144, 1),
                      "mean_us_at_144_mhz_estimate": round(sum(t[1] for t in ticks) / len(ticks) / 144, 1)}))


if __name__ == "__main__":
    main(*sys.argv[1:])
