#!/usr/bin/env python3
"""Read-only status and measurements of the replacement A8 gimbal firmware, over USB.

    a8_status.py status                 what runs, its health and each link
    a8_status.py measure --out FILE     samples of every sensor, and all encoder registers

NEVER TRIED ON HARDWARE. It sends only questions, and only to the replacement firmware. Nothing
it sends can write flash, an encoder register or a motor output.

KEEP THE MEASUREMENT FILE AND DO NOT PUBLISH IT. The encoder registers hold this unit's electrical
zeros, which exist nowhere else: not in a flash backup, and not on any other unit.
"""
import argparse
import json
import math
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import a8_loader_protocol as proto  # noqa: E402

COMMAND, MEASURE, ENCODERS = 0x70, 0x71, 0x72
REFUSED, FLASH_FAILED = 0xEE, 0xE1
HEALTH = ("crystal", "imu_found", "imu_valid", "encoder_yaw", "encoder_roll", "encoder_pitch",
          "healthy", "usb_serviced", "motors_active", "heater_cut_off", "usb_proof_recorded")
LEVELS = ("unknown", "ok", "degraded", "failed")
LAYOUT = struct.Struct("<B20sHHHBBIIHBBIIIIIIHHH5B6H")
FIELDS = ("layout", "build_id", "boots", "unfinished_boots", "crashes", "guard_status", "warm_boot",
          "reset_flags", "uptime_ms", "health", "controller_state", "config_error", "controller_faults",
          "sensor_timeouts", "fault_count", "fault_cause", "fault_pc", "fault_cfsr", "usb_bus_resets",
          "usb_restarts", "usb_dropped_replies", "board", "external_link", "camera_link", "adc", "usb",
          "external_restarts", "external_line_errors", "external_frames", "camera_restarts",
          "camera_line_errors", "camera_frames")
LINKS = FIELDS[21:26]
# Names of related parts. None is confirmed for the N32G4FR.
RESET_BITS = {26: "reset pin", 27: "power", 28: "software", 29: "watchdog", 30: "window watchdog",
              31: "low power"}

AXES = ("yaw", "roll", "pitch")
SAMPLE = struct.Struct("<4BIIHH3Hh3h3h9H3HII3H")
FLAGS = ("crystal", "imu_found", "imu_valid", "encoder_yaw", "encoder_roll", "encoder_pitch",
         "adc_running", "pa9_high")
REGISTERS = struct.Struct("<BB" + "I32s" * 3)
WARNING = ("KEEP THIS FILE. DO NOT PUBLISH IT. The encoder registers hold this unit's electrical "
           "zeros and exist nowhere else.")


def request() -> bytes:
    return proto.build_frame(COMMAND)


def frames(data: bytes):
    """Every well-formed reply as (command, sequence, payload)."""
    i = 0
    while i + 12 <= len(data):
        end = i + 11 + data[i + 3]
        if data[i] == 0xAA and data[i + 4] == 0x55 and data[i + 7:i + 10] == b"\x2e\xd0\xf0" \
                and end < len(data) and data[end] == 0x66:
            yield data[i + 10], data[i + 5] | data[i + 6] << 8, data[i + 11:end]
            i = end + 1
        else:
            i += 1


def unpack(payload: bytes) -> dict:
    status = dict(zip(FIELDS, LAYOUT.unpack(payload)))
    status["build_id"] = status["build_id"].hex()
    status["health"] = [name for bit, name in enumerate(HEALTH) if status["health"] >> bit & 1]
    for name in LINKS:
        status[name] = LEVELS[status[name]] if status[name] < len(LEVELS) else status[name]
    return status


def decode(data: bytes) -> dict:
    """The last status reply in data. Raises ValueError if there is none."""
    payloads = [p for command, _, p in frames(data) if command == COMMAND and len(p) == LAYOUT.size and p[0] == 2]
    if not payloads:
        raise ValueError("no status reply")
    return unpack(payloads[-1])


def reset_cause(flags: int) -> str:
    """Flags pile up over resets. The loader clears them after a watchdog reset."""
    names = [name for bit, name in RESET_BITS.items() if flags >> bit & 1]
    return " and ".join(names) if names else "watchdog, probably: the loader cleared the flags"


def sample(payload: bytes) -> dict:
    """Raw readings, with the scales that the stock firmware uses."""
    v = SAMPLE.unpack(payload)
    if v[0] != 1:
        raise ValueError("unknown measurement layout")
    temperature, accel, gyro, currents = v[11], v[12:15], v[15:18], v[18:27]
    return dict(
        flags=[name for bit, name in enumerate(FLAGS) if v[1] >> bit & 1],
        imu_id=v[2], pa9_level=v[1] >> 7, pa9_pin_setup=v[3], uptime_ms=v[4], ticks=v[5],
        tick_us=v[6], core_mhz=v[7], encoder_counts=dict(zip(AXES, v[8:11])),
        temperature_raw=temperature, temperature_c=round(temperature / 132.48 + 25, 2),
        accel_raw=accel, accel_g=[round(x / 4096, 4) for x in accel],
        gyro_raw=gyro, gyro_dps=[round(x / 65.536, 3) for x in gyro],
        current_raw=currents, current_sense_v=[round(x * 3.3 / 4096, 4) for x in currents],
        supply_raw=v[27], supply_v=v[28] / 1000, adc_age_ms=v[29], sensor_reads=v[30], late_reads=v[31],
        tick_late_cycles_max=v[32], control_done_us_max=v[33], main_gap_us_max=v[34])


def registers(payload: bytes) -> dict:
    v = REGISTERS.unpack(payload)
    if v[0] != 1:
        raise ValueError("unknown register layout")
    result = {}
    for i, axis in enumerate(AXES):
        same, values = v[2 + 2 * i], v[3 + 2 * i]
        result[axis] = dict(values=list(values), hex=values.hex(" "),
                            reads_that_differed=[r for r in range(32) if not same >> r & 1],
                            zero_registers=values[0] | values[1] << 8)
    return dict(bus_answered=bool(v[1]), axes=result)


def summary(samples, seconds):
    """Mean and spread. The clock ratio compares the gimbal's tick with this computer's clock."""
    def spread(values):
        mean = sum(values) / len(values)
        return dict(mean=round(mean, 4), min=min(values), max=max(values),
                    deviation=round(math.sqrt(sum((x - mean) ** 2 for x in values) / len(values)), 4))
    first, last = samples[0], samples[-1]
    ticks = (last["ticks"] - first["ticks"]) & 0xFFFFFFFF
    out = {f"encoder_{axis}": spread([s["encoder_counts"][axis] for s in samples]) for axis in AXES}
    for name in ("accel_g", "gyro_dps", "current_sense_v"):
        for i in range(len(first[name])):
            out[f"{name}_{i}"] = spread([s[name][i] for s in samples])
    for name in ("temperature_c", "supply_v"):
        out[name] = spread([s[name] for s in samples])
    out["pa9_level"] = sorted({s["pa9_level"] for s in samples})
    out["gimbal_time_over_computer_time"] = round(ticks * first["tick_us"] / 1e6 / seconds, 5) if seconds > 0 else None
    return out


# --- commands ----------------------------------------------------------------------
def problems(result):
    """What the owner should not ignore in a measurement."""
    last, table, found = result["samples"][-1], result["encoder_registers"], []
    missing = [name for name in FLAGS[:7] if name not in last["flags"]]
    if missing:
        found.append("not working: " + ", ".join(missing))
    if not table["bus_answered"]:
        found.append("the encoder registers could not be read")
    for axis, entry in table["axes"].items():
        if entry["reads_that_differed"]:
            found.append(f"{axis} encoder: registers {entry['reads_that_differed']} read differently twice")
        if len(set(entry["values"])) == 1:
            found.append(f"{axis} encoder: every register reads {entry['values'][0]}, so nothing answered")
    return found


def write_private(path, result):
    """A new file that only this user can read. Never overwrites an older one."""
    with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w", encoding="utf-8") as handle:
        json.dump(result, handle, indent=1)
        handle.write("\n")


RETRY = ("Unplug USB and power. Wait 5 seconds. Connect power, then USB. Run: a8_update.py identify\n"
         "Then run the same command again.")


def run(args, bus, ui):
    import a8_update as up          # imports this module, so not at the top
    updater = up.Updater(bus, ui)
    try:
        info = updater.identify()
        ui.hide(info.unit_id)
        if info.mode != "replacement":
            ui.say(f"Found {info.mode} {info.version}. Only the replacement firmware has measurements. "
                   "Nothing else was asked.")
            return up.REFUSED

        def ask(command, size):
            reply = updater.link.ask(proto.build_frame(command), command, lambda p: len(p) == size)
            if reply is None:
                raise up.Stop("The gimbal did not answer. This tool and the firmware may not match.")
            return reply
        status = unpack(ask(COMMAND, LAYOUT.size))
        if status["layout"] != 2:
            raise up.Stop("This tool and the firmware do not match.")
        ui.say("Found: " + info.describe())
        for name, value in status.items():
            ui.say(f"  {name}: {', '.join(value) if isinstance(value, list) else value}")
        ui.say("  reset cause, unconfirmed: " + reset_cause(status["reset_flags"]))
        if args.command == "status":
            return up.OK
        table = registers(ask(ENCODERS, REGISTERS.size))
        samples, began, ended = [], bus.now(), 0
        for index in range(args.samples):
            if index:
                bus.sleep(args.interval)
            samples.append(sample(ask(MEASURE, SAMPLE.size)))
            began, ended = began if index else bus.now(), bus.now()
        result = dict(warning=WARNING, unit_id=info.unit_id, taken=time.strftime("%Y-%m-%d %H:%M:%S"),
                      firmware=info.version, status=status, encoder_registers=table,
                      summary=summary(samples, ended - began), samples=samples)
        write_private(args.out, result)
        ui.say(f"Saved {len(samples)} samples and the encoder registers to {args.out}")
        ui.say(WARNING)
        found = problems(result)
        for text in found:
            ui.say("PROBLEM: " + text)
        return up.NOT_CONFIRMED if found else up.OK
    except (up.Stop, up.LinkLost, up.PortUnavailable) as error:
        ui.say(f"STOPPED: {str(error).rstrip('.') or 'the USB connection was lost'}. Nothing was changed.")
        ui.say("NEXT: " + up.runnable(getattr(error, "step", None) or RETRY))
        return up.REFUSED
    except OSError as error:
        ui.say(f"STOPPED: cannot write {args.out}: {error.strerror}. Nothing was changed.")
        ui.say("NEXT: Give --out a new file name in a folder that you can write to, and run the command again.")
        return up.REFUSED
    finally:
        updater.close()


def parser():
    top = argparse.ArgumentParser(description="Read status and measurements. Read only. Never tried on hardware.")
    commands = top.add_subparsers(dest="command", required=True)
    commands.add_parser("status", help="show health, links and the last fault")
    measure = commands.add_parser("measure", help="save all sensors and encoder registers to a private file")
    measure.add_argument("--out", required=True, help="new file to keep. Do not publish it")
    measure.add_argument("--samples", type=int, choices=range(2, 10001), metavar="N", default=100)
    measure.add_argument("--interval", type=float, default=0.1, help="seconds between samples")
    return top


def main(argv=None):
    args = parser().parse_args(argv)
    if args.command == "measure" and os.path.lexists(args.out):
        print(f"STOPPED: {args.out} exists. No gimbal was contacted.\n"
              "NEXT: Give --out a new file name and run the command again.")
        return 2
    import a8_update
    from a8_usb_serial import SystemBus     # the only use of the real serial code
    try:
        bus = SystemBus()
    except a8_update.PortUnavailable as error:
        print(f"STOPPED: {error} No gimbal was contacted.\nNEXT: Put that right, then run the same command again.")
        return 2
    return run(args, bus, a8_update.Console())


if __name__ == "__main__":
    import a8_status            # one copy of this module, shared with a8_update
    sys.exit(a8_status.main())
