"""Compare the linked image, GNU ld map, and Renode platform to the fixture."""
import json
from pathlib import Path
import re
import struct

HERE = Path(__file__).resolve().parent
PROFILE = json.loads((HERE / "platform.json").read_text())
PLANT = json.loads((HERE / "plant.json").read_text())
MEMORY = PROFILE["memory"]
STACK_MARGIN = 1024  # bytes of the reserved stack that no run may touch
SECTIONS = {".vectors", ".text", ".data", ".bss", ".retained", ".stack"}


class BudgetError(ValueError):
    pass


def verify(ok, message):
    if not ok:
        raise ValueError(message)


def check_map(path):
    sections = {}
    spans = {"flash": [], "ram": []}

    def allocate(region, start, size):
        base = int(MEMORY[region]["base"], 0)
        excess = start + size - base - MEMORY[region]["bytes"]
        verify(size and start >= base, f"invalid {region} allocation")
        if excess > 0:
            raise BudgetError(f"{region} exceeds limit by {excess} byte")
        for lo, hi in spans[region]:
            verify(start >= hi or start + size <= lo, f"overlap in {region}")
        spans[region].append((start, start + size))

    text = path.read_text()
    rows = re.findall(r"^(\.\S+)\s+(0x\w+)\s+(0x\w+)(?: load address (0x\w+))?", text, re.M)
    for name, address, size, load in rows:
        if name not in SECTIONS:
            verify(int(address, 16) == 0 or int(size, 16) == 0, f"unplanned section {name}")
            continue
        verify(name not in sections, f"duplicate {name}")
        address, size = int(address, 16), int(size, 16)
        allocate("flash" if name in (".vectors", ".text") else "ram", address, size)
        if name == ".data":
            allocate("flash", int(load, 16), size)
        sections[name] = (address, size, int(load, 16) if load else address)
    verify(sections.keys() == SECTIONS, "incomplete map")
    for region in spans:
        origin, length = re.search(rf"^{region.upper()}\s+(0x\w+)\s+(0x\w+)", text, re.M).groups()
        verify(int(origin, 16) == int(MEMORY[region]["base"], 0) and
               int(length, 16) == MEMORY[region]["bytes"], "linker region mismatch")
    return sections


def check_platform():
    content = (HERE / "platform.repl").read_text()
    devices = dict(re.findall(r"^(\w+): .*?@ sysbus (0x\w+)", content, re.M))
    expected = {**{k: v for k, v in MEMORY.items() if isinstance(v, dict)},
                **{k: v for k, v in PROFILE["peripherals"].items() if "base" in v}}
    verify(devices == {k: v["base"] for k, v in expected.items()}, "peripheral inventory mismatch")
    end = 0
    for name, base in sorted(devices.items(), key=lambda item: int(item[1], 0)):
        spec = expected[name]
        verify(int(base, 0) >= end, f"overlapping {name}")
        end = int(base, 0) + spec["bytes"]
        if name not in ("nvic", "uart"):
            size = re.search(rf"^{name}: .*\n    size: (\w+)", content, re.M)
            verify(size and int(size[1], 0) == spec["bytes"], f"{name} size")
    cpu = PROFILE["cpu"]
    nvic, uart = expected["nvic"], expected["uart"]
    verify(cpu["type"] == "cortex-m4" and cpu["abi"] == "AAPCS soft" and
           cpu["endian"] == "little" and cpu["fpu"] == "unused", "unsupported CPU profile")
    verify('cpuType: "cortex-m4"' in content and nvic["exception"] == 15 and
           f'systickFrequency: {nvic["systick_hz"]}\n' in content and
           f'frequency: {uart["clock_hz"]}\n' in content and
           f'PerformanceInMips: {cpu["synthetic_mips"]}\n' in content, "CPU or clocks")
    verify(uart["baud"] == 230400 and uart["format"] == "8N1" and uart["irq"] is None,
           "unsupported UART configuration")
    verify(PROFILE["timing"] == dict(period_us=1000, max_interval_us=1500, max_age_us=2000,
                                     uart_timeout_us=3000, quantum_us=10, reserved_us=200),
           "incompatible timing profile")
    mechanism = PROFILE["mechanism"]
    verify(PROFILE["forbidden_offsets"] == dict(enable=0, pwm=4, gpio=8, dma=12) and
           mechanism["axes"] == ["roll", "pitch", "yaw"] and mechanism["enabled_axes"] == 0 and
           mechanism["limit_nm"] == 0 and mechanism["drive"] == "inhibit_only",
           "incompatible drive description")


def verify_identity(elf, machine):
    """Refuse an image built for another profile, protocol or algorithm."""
    data = Path(elf).read_bytes()
    found = {struct.unpack_from("<8sI20s16s", data, m.start()) for m in re.finditer(rb"GMCU-ID\0", data)
             if m.start() + 48 <= len(data)}
    verify(len(found) == 1, f"expected one image identity, found {len(found)}")
    _, protocol, profile, algorithm = found.pop()
    actual = (profile.rstrip(b"\0").decode("ascii", "replace"), protocol, algorithm.rstrip(b"\0").decode("ascii", "replace"))
    expected = (machine["profile"], machine["protocol"], machine["algorithm"])
    verify(actual == expected, f"image is {actual}, machine needs {expected}")
    return actual[2]


def verify_controller(link_map, symbols, disassembly):
    """Prove from the map that the portable controller is linked, and that the image calls it."""
    step = re.search(r"^(\w+) T Gimbal::Controller::step\(", symbols, re.M)
    verify(step, "Gimbal::Controller::step is not linked")
    address = int(step[1], 16)
    for symbol, name in ((address, "core_controller.o"), (None, "core_pid_min.o"), (None, "core_trajectory.o"), (None, "core_monitor.o"),
                         (None, "gimbal_mcu_axis_pid.o")):
        part = re.search(rf"^ \.text\s+(0x\w+)\s+(0x\w+) {re.escape(name)}$", link_map, re.M)
        verify(part and int(part[2], 16), f"{name} contributes no code")
        start, size = int(part[1], 16), int(part[2], 16)
        verify(symbol is None or start <= symbol < start + size, f"Controller::step is outside {name}")
    verify(not re.search(r"stub", symbols, re.I), "a stub is linked")
    main = re.search(r"^\w+ <Renode::image_main\(.*?(?=^\w+ <|\Z)", disassembly, re.M | re.S)
    verify(main and re.search(rf"\bbl\s+{address:x} <Gimbal::Controller::step\(", main[0]),
           "image_main does not call Gimbal::Controller::step")
    return dict(step=hex(address), object="core_controller.o")


def inspect_elf(work, tool, name, machine):
    check_platform()
    elf = name + ".elf"
    algorithm = verify_identity(work / elf, machine)
    sections = check_map(work / (name + ".map"))
    table = tool("objdump", "-h", elf)
    actual = {}
    for section, size, vma, lma, flags in re.findall(
            r"^\s*\d+ (\.\S+)\s+(\w+)\s+(\w+)\s+(\w+).*\n([^\n]+)", table, re.M):
        if "ALLOC" in flags:
            actual[section] = (int(vma, 16), int(size, 16), int(lma, 16))
    verify(actual == sections, f"ELF/map mismatch {actual} vs {sections}")
    symbols = tool("nm", "-C", elf)
    verify(not re.search(r"motor|commutat|pwm|flash|release|malloc|operator new", symbols, re.I),
           "unexpected driver or heap symbol")
    evidence = (work / (name + ".map")).read_text(), symbols, tool("objdump", "-dC", elf)
    controller = verify_controller(*evidence)
    # The proof itself must fail for an image whose controller comes from elsewhere.
    for broken in ((evidence[0].replace("core_controller.o", "adapter.o"), *evidence[1:]),
                   (evidence[0], symbols.replace("Gimbal::Controller::step(", "Temporary::step("), evidence[2]),
                   (*evidence[:2], evidence[2].replace("<Gimbal::Controller::step(", "<Temporary::step("))):
        try:
            verify_controller(*broken)
        except ValueError:
            continue
        raise RuntimeError("controller proof accepted an image without the controller")
    tool("objcopy", "-O", "binary", elf, "image.bin")
    image = (work / "image.bin").read_bytes()
    vectors = struct.unpack_from("<16I", image)
    base = int(PROFILE["cpu"]["vector_base"], 0)
    verify(sections[".vectors"] == (base, 64, base), "vector table")
    bottom, stack_size, _ = sections[".stack"]
    verify(vectors[0] == bottom + stack_size and vectors[0] % 8 == 0 and
           stack_size == MEMORY["stack_bytes"], "invalid stack")
    for i, handler in [(1, "reset_handler"), (15, "systick_handler")]:
        address = int(re.search(rf"^(\w+) T {handler}$", symbols, re.M)[1], 16)
        verify(vectors[i] == address + 1 and vectors[i] & 1 and
               base + 64 <= address < sections[".data"][2], f"invalid Thumb {handler}")
    header = tool("readelf", "-hA", elf)
    verify(re.search(rf"Entry point address:\s+{vectors[1]:#x}\b", header) and
           "little endian" in header and "soft-float ABI" in header and "v7E-M" in header,
           "unexpected entry or CPU ABI")
    return algorithm, dict(sections=sections, controller=controller, flash_bytes=len(image), initial_sp=vectors[0],
                           reset_vector=vectors[1],
                           ram_bytes=sum(s for n, (_, s, _) in sections.items()
                                         if n not in (".vectors", ".text")),
                           stack_reserved_bytes=stack_size)
