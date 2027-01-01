"""Host side of the task 7 exchange: validate one response, then advance the plant once."""
from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import re
import socket
import struct
import subprocess

from gimbal_mcu.sim import controller as core
from gimbal_mcu.sim.plant import Joint, Sensors
from gimbal_mcu.sim.trace import Recorder, pack
from gimbal_mcu.simulation import INERTIA, tune

from memory import PLANT, verify_identity
from scenarios import COVERAGE, STACK_PROBE, require, stack_used

HERE = Path(__file__).resolve().parent
PERIOD_US = 1000
# Mirrors boards/sim_a8_renode/mailbox.h, which asserts the same sizes.
REQUEST = struct.Struct("<4I2Q6f2I6I2Q6f2I")
RESPONSE = struct.Struct("<4I2Q3I3f8I3f3fQ3B3B2x2I")
assert (REQUEST.size, RESPONSE.size) == (136, 136)
EVENTS = {"arm": 1, "disarm": 2, "clear_fault": 4}
SCALARS = "fault_bits primary_fault state stop_reason command_result lease_source saturated_axes unproven_axes".split()
TORQUE = 1  # Drive_Kind::TORQUE
EXTRAS = "degraded_axes uncalibrated_axes probing".split()
NO_COMMAND = (0,) * 8 + (0.0,) * 6


class ExchangeError(Exception):
    def __init__(self, reason, tick, expected, observed):
        super().__init__(f"{reason} at tick {tick}: expected {expected}, observed {observed}")
        self.reason, self.tick = reason, tick


@dataclass
class Exchange:
    """Accepts exactly one current, complete and coherent response per tick."""
    epoch: int
    tick: int = 0

    def accept(self, commits, tick):
        def check(reason, expected, observed):
            if expected != observed:
                raise ExchangeError(reason, tick, expected, observed)

        if not commits:
            raise ExchangeError("missing", tick, "one response", "none")
        check("size", RESPONSE.size, len(commits[0]))
        v = RESPONSE.unpack(commits[0])
        schema, epoch, number, enabled, now_us, fault_time_us = v[:6]
        response = dict(zip(SCALARS, v[12:20]), schema=schema, epoch=epoch, tick=number, enabled_axes=enabled,
                        now_us=now_us, fault_time_us=fault_time_us, kind=list(v[6:9]), demand=list(v[9:12]),
                        setpoint_rad=list(v[20:23]), setpoint_rads=list(v[23:26]), drive_fault_time_us=v[26],
                        degraded_reason=list(v[27:30]), **dict(zip(EXTRAS, v[30:33])), commit=v[34])
        check("schema", PLANT["protocol"], schema)
        check("epoch", self.epoch, epoch)
        if number < tick or v[34] < tick:
            raise ExchangeError("stale", tick, tick, [number, v[34]])
        if number > tick:
            raise ExchangeError("out_of_order", tick, tick, number)
        check("commit", tick, v[34])
        check("timestamp", tick * PERIOD_US, now_us)
        check("mask", 0, enabled & ~core.ALL_AXES)
        check("kind", [TORQUE * (enabled >> i & 1) for i in range(3)], response["kind"])
        for name in ("demand", "setpoint_rad", "setpoint_rads"):
            if not all(map(math.isfinite, response[name])):
                raise ExchangeError("non_finite", tick, "finite " + name, response[name])
        if max(map(abs, response["demand"])) > PLANT["torque_limit_nm"] + 1e-8:
            raise ExchangeError("demand_limit", tick, PLANT["torque_limit_nm"], response["demand"])
        if response["fault_bits"] and enabled:
            raise ExchangeError("fault_mask", tick, "inhibited while faulted", enabled)
        if len(commits) > 1:
            raise ExchangeError("duplicate", tick, "one response", len(commits))
        return response


class Session:
    """One Renode process, one plant and one trace."""

    def __init__(self, name, work, elf="plant.elf", seed=0, load=1.0, sensors=None, boot=1, pose=(0.0, 0.0, 0.0),
                 polarity=(1, 1, 1)):
        self.name, self.work, self.boot = name, Path(work), boot
        verify_identity(self.work / elf, PLANT)
        self.gains = [tune(INERTIA[axis]) for axis in core.AXES]
        self.sensors = sensors or Sensors(seed=seed)
        self.joints = [Joint(INERTIA[axis] * load, angle, low=core.limits(i)[0], high=core.limits(i)[1])
                       for i, (axis, angle) in enumerate(zip(core.AXES, pose))]
        self.polarity = polarity
        self.initial = dict(plant_seed=seed, load=load, initial_pose_rad=list(pose), boot=boot)
        self.restart(boot, 1)
        self.plant_steps = 0
        self.failure = None
        self.last = None
        self.boots = 1
        self.log = self.work / (name + ".log")
        with socket.create_server(("127.0.0.1", 0)) as server:
            server.settimeout(60)
            script = self.work / (name + ".resc")
            script.write_text(f"""$platform=@{HERE}/platform.repl
$elf=@{self.work}/{elf}
$poison=@{self.work}/poison.bin
include @{HERE}/boot.resc
machine LoadPlatformDescription @{HERE}/plant.repl
sysbus WriteDoubleWord 0x40003008 {boot}
include @{HERE}/bridge.py
python "serve({server.getsockname()[1]})"
{STACK_PROBE}
python "print('FINISHED')"
quit
""")
            self.stream = self.log.open("w")
            self.process = subprocess.Popen(
                [os.environ["DIAG_RENODE"], "--disable-gui", "--plain", "--console", "-e", f"include @{script}"],
                stdin=subprocess.DEVNULL, stdout=self.stream, stderr=subprocess.STDOUT)
            try:
                self.socket, _ = server.accept()
            except OSError:
                self.process.kill()
                raise RuntimeError(f"{name}: Renode did not connect, see {self.log}")
        self.socket.settimeout(60)
        self.file = self.socket.makefile("r")

    def restart(self, boot, resets):
        self.recorder = Recorder(self.gains, self.sensors.seed)
        self.recorder.header.update(self.initial, boot=boot, controller="emulated Cortex-M4", lease_us=PLANT["lease_us"])
        self.exchange = Exchange(boot * 256 + resets)
        self.tick = 0

    def ask(self, *words):
        self.socket.sendall((" ".join(map(str, words)) + "\n").encode())
        reply = self.file.readline().strip()
        if not reply or reply == "unknown":
            raise RuntimeError(f"{self.name}: bridge failed on {words[0]}, see {self.log}")
        return [bytes.fromhex(item) for item in reply.split(",")] if reply not in ("ok", "-") else []

    def reset(self, boot):
        """Warm reset mid-run. RAM survives, the cold boot ID does not."""
        self.boots += 1
        self.ask("reset", boot)
        self.restart(boot, self.boots)

    def step(self, events=(), command=None, disturbance=(0.0, 0.0, 0.0), change=None, tamper=None):
        """Run one tick. change edits the sample. tamper edits the list of raw responses."""
        if self.failure:
            raise self.failure
        tick = self.tick + 1
        now_us = tick * PERIOD_US
        time_us, angles, rates = self.sensors.read(now_us, self.joints)
        sample = core.Sample(time_us=max(time_us, 0), angle_rad=core.Vector(*angles), rate_rads=core.Vector(*rates),
                             valid_axes=core.ALL_AXES, calibrated_axes=core.ALL_AXES)
        for field, value in (change or {}).items():
            if isinstance(value, tuple):
                getattr(sample, field)[value[0]] = value[1]
            else:
                setattr(sample, field, value)
        c = command
        wire = NO_COMMAND if c is None else (1, c.source, c.mode, c.earth_axes, c.axes, int(c.takeover), c.receipt_us,
                                             c.expiry_us, *c.angle_rad, *c.rate_rads)
        request = REQUEST.pack(PLANT["protocol"], self.exchange.epoch, tick, sum(EVENTS[e] for e in events), now_us,
                               sample.time_us, *sample.angle_rad, *sample.rate_rads, sample.valid_axes,
                               sample.drive_fault_axes, *wire, 0, tick)
        commits = self.ask("step", request.hex(), PERIOD_US + (500 if tick == 1 else 0))
        if tamper:
            commits = tamper(commits)
        try:
            response = self.exchange.accept(commits, tick)
        except ExchangeError as error:
            self.failure = error
            raise
        self.tick, self.last, self.raw = tick, response, commits[0]
        output = core.Output(enabled_axes=response["enabled_axes"], state=response["state"],
                             fault_bits=response["fault_bits"], primary_fault=response["primary_fault"],
                             fault_time_us=response["fault_time_us"], stop_reason=response["stop_reason"],
                             command_result=response["command_result"], lease_source=response["lease_source"],
                             saturated_axes=response["saturated_axes"],
                             unproven_axes=response["unproven_axes"], setpoint_rad=core.Vector(*response["setpoint_rad"]),
                             setpoint_rads=core.Vector(*response["setpoint_rads"]),
                             drive_fault_time_us=response["drive_fault_time_us"],
                             degraded_reason=(core.ct.c_uint8 * 3)(*response["degraded_reason"]),
                             **{name: response[name] for name in EXTRAS})
        for i in range(3):
            output.axis[i].kind, output.axis[i].torque_nm = response["kind"][i], response["demand"][i]
        self.recorder.add(now_us, list(events), sample, command, disturbance, output, {})
        for i, joint in enumerate(self.joints):
            torque = response["demand"][i] * self.polarity[i] if response["enabled_axes"] >> i & 1 else 0.0
            joint.step(torque + disturbance[i], PERIOD_US * 1e-6)
        self.plant_steps += 1
        record = self.recorder.ticks[-1]
        record["tick"] = tick
        record["wire"] = {key: [pack(x) for x in value] if isinstance(value, list) else value
                          for key, value in response.items()}
        record["plant"] = dict(steps=self.plant_steps, angle_rad=[j.angle for j in self.joints],
                               rate_rads=[j.rate for j in self.joints])
        return response

    def save(self, suffix=""):
        path = self.work / f"{self.name}{suffix}.ndjson"
        self.recorder.save(path)
        return path

    def close(self):
        """Stop Renode and apply the same bus checks as task 6."""
        try:
            self.socket.sendall(b"quit\n")
            self.process.wait(30)
        finally:
            self.process.kill()
            self.socket.close()
            self.stream.close()
        data = self.log.read_text()
        coverage = [(int(a, 16), int(v, 16)) for a, v in re.findall(r"COVER (\w+) (\w+)", data)]
        require(coverage, list(COVERAGE.items()), "monitor probes")
        require(data.count("FORBIDDEN"), 0, "physical output writes")
        require(re.findall(r".*(?:\[ERROR\]|\[WARNING\]|There was an error|Exception:).*", data), [], "Renode diagnostics")
        self.stack_bytes = stack_used(data)
        require(data.count("FINISHED"), 1, "shutdown")
        require(data.count("Setting initial values: PC ="), self.boots, "boots through the vector table")


def replay_native(path):
    """Feed the recorded inputs to the native controller. Return the first divergence or None.

    Uses only the file, never the plant. Integers must match exactly.
    """
    lines = [json.loads(line) for line in Path(path).read_text().splitlines()]
    controller = core.Controller(lines[0]["gains"])
    tolerance = PLANT["tolerance"]
    worst = 0.0
    for record in lines[1:]:
        for event in record["events"]:
            getattr(controller, event)()
        records = []
        for kind, values in ((core.Sample, record["sample"]), (core.Command, record["command"])):
            fields = {k: core.Vector(*(float(x["float"]) if isinstance(x, dict) else x for x in v))
                      if isinstance(v, list) else v for k, v in (values or {}).items() if k != "age_us"}
            records.append(kind(**fields) if values else None)
        output = controller.step(record["now_us"], *records)
        wire = record["wire"]
        native = {name: getattr(output, name) for name in SCALARS + EXTRAS + ["enabled_axes", "fault_time_us", "drive_fault_time_us"]}
        native["degraded_reason"] = list(output.degraded_reason)
        native["kind"] = [axis.kind for axis in output.axis]
        for name, value in native.items():
            if wire[name] != value:
                return dict(tick=record["tick"], field=name, native=value, emulated=wire[name]), worst
        for name, key, values in (("demand", "torque_nm", [axis.torque_nm for axis in output.axis]),
                                  ("setpoint_rad", "setpoint_rad", output.setpoint_rad),
                                  ("setpoint_rads", "setpoint_rads", output.setpoint_rads)):
            errors = [abs(a - b) for a, b in zip(wire[name], values)]
            if not all(error <= tolerance[key] for error in errors):
                return dict(tick=record["tick"], field=name, native=list(values), emulated=wire[name]), worst
            if name == "demand":
                worst = max(worst, *errors)
    return None, worst
