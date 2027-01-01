"""Mutation run over the author's own tests. usage: mutate.py SHARD SHARDS [LIST-ONLY] ; run from gimbal_mcu/.."""
import json, os, random, re, shutil, subprocess, sys, tempfile
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
FILES = {"stabiliser.cpp": 260, "estimator.cpp": 130, "pointing.cpp": 110, "controller.cpp": 90, "monitor.cpp": 70, "trajectory.cpp": 40, "kinematics.cpp": 30, "vehicle_aid.cpp": 70, "stock_pid.h": 20, "sensor_guard.cpp": 80}
UNITS = "kinematics imu estimator sensor_guard vehicle_aid stabiliser controller monitor pid_voltage profile trajectory pointing".split()
REVIEW = {"regressions": [], "defects": [], "reversed": [], "loop": [], "longrun": ["0.05"], "pointing_cases": [], "status": [], "estimator_cases": ["short"]}
def mutants():
    out = []
    for name, keep in FILES.items():
        found = []; lines = (ROOT / "gimbal_mcu/core" / name).read_text().split("\n"); inside = False
        for i, line in enumerate(lines):
            code = line.split("//")[0]
            if not code.strip() or code.strip().startswith(("#", "namespace", "using", "case", "return Gimbal", "struct", "class")): continue
            def sub(a, b, n=1):
                for m in re.finditer(a, code): found.append((i, code[:m.start()] + m.expand(b) + code[m.end():]))
            sub(r" \+ ", " - "); sub(r" - ", " + "); sub(r" \+= ", " -= "); sub(r" -= ", " += "); sub(r" && ", " || "); sub(r" \|\| ", " && ")
            sub(r" < ", " >= "); sub(r" > ", " <= "); sub(r" >= ", " < "); sub(r" <= ", " > "); sub(r" == ", " != "); sub(r" != ", " == ")
            sub(r"(?<![\w.])(\d+\.\d+(?:e-?\d+)?)f", r"(\1f * 1.3f)"); sub(r"= -(?=[a-z(])", "= "); sub(r"\(!", "("); sub(r"\btrue\b", "false"); sub(r"\bfalse\b", "true")
            sub(r"\bROLL\b(?=\])", "PITCH"); sub(r"\bYAW\b(?=\])", "PITCH")
            if re.match(r"\s+(?!return|const|float|constexpr|uint|bool|break|continue|Vector3|int)[\w.:\[\]>()-]+(\s*=\s*|\(|\+\+|--).*;\s*$", code): found.append((i, "    ;"))
        random.Random(11).shuffle(found); seen = set()
        for i, new in found:
            if (i, new) in seen or len(seen) >= keep: continue
            seen.add((i, new)); out.append((name, i, lines[i], new))
    return out
def main(shard, shards):
    todo = mutants(); mine = todo[shard::shards]
    work = Path(tempfile.mkdtemp()); shutil.copytree(ROOT / "gimbal_mcu", work / "gimbal_mcu"); shutil.copytree(ROOT / "include", work / "include"); M = work / "gimbal_mcu"; O = work / "o"; O.mkdir()
    X = ["g++", "-std=gnu++17", "-O2", "-w", "-I", str(work / "include")]; V = ["-DGIMBAL_ALGORITHM_PID_VOLTAGE"]; N = ["-DGIMBAL_ALGORITHM_PID_MIN"]
    def sh(c, t=300):
        try: return subprocess.run(c, capture_output=True, text=True, timeout=t)
        except subprocess.TimeoutExpired: return None
    def cc(src, obj, flags): r = sh([*X, *flags, "-c", str(src), "-o", str(O / obj)]); return r and r.returncode == 0
    core = ["controller", "profile", "trajectory", "monitor", "pid_min"]
    sh(["gcc", "-O2", "-c", str(M / "axis_pid.c"), "-o", str(O / "axis.o")]); ok = cc(M / "boards/sim_a8_voltage/profile.cpp", "bv.o", V) and cc(M / "boards/sim_a8/profile.cpp", "bm.o", N)
    for u in UNITS: ok = ok and cc(M / f"core/{u}.cpp", f"v_{u}.o", V)
    for u in core: ok = ok and cc(M / f"core/{u}.cpp", f"m_{u}.o", N)
    links = [p.stem for p in (M / "protocols").glob("*.cpp")]
    for p in links: ok = ok and cc(M / f"protocols/{p}.cpp", f"p_{p}.o", V)
    ok = ok and cc(M / "sim/gimbal_plant.cpp", "plant.o", V) and cc(M / "tests/test_stabiliser.cpp", "ts.o", V) and cc(M / "tests/test_pointing.cpp", "tp.o", V) and cc(M / "tests/test_core.cpp", "tc.o", N) and cc(M / "hal/actuator_group.cpp", "hal.o", N)
    for p in REVIEW: ok = ok and cc(M / f"review/{p}.cpp", f"r_{p}.o", V)
    assert ok, "build"
    v = lambda *n: [str(O / f"{x}.o") for x in n]
    def link():
        a = sh(["g++", *v(*(f"v_{u}" for u in UNITS[:6]), "plant", "ts"), "-o", str(O / "TS")]); b = sh(["g++", *v(*(f"v_{u}" for u in UNITS), *(f"p_{p}" for p in links), "axis", "bv", "plant", "tp"), "-o", str(O / "TP")])
        c = sh(["g++", *v(*(f"m_{u}" for u in core), "axis", "bm", "hal", "tc"), "-o", str(O / "TC")])
        d = [sh(["g++", *v(*(f"v_{u}" for u in UNITS), "axis", "bv", f"r_{p}"), "-o", str(O / f"R{p}")]) for p in REVIEW]; return [x.stderr[-300:] for x in (a, b, c, *d) if x.returncode]
    def test(name):
        runs = []
        if name in ("controller.cpp", "monitor.cpp", "trajectory.cpp"): runs.append(("core", ["TC"]))
        if name in ("stabiliser.cpp", "estimator.cpp", "kinematics.cpp", "vehicle_aid.cpp", "stock_pid.h", "sensor_guard.cpp"): runs.append(("stabiliser", ["TS"]))
        if name != "trajectory.cpp": runs += [(c, ["TP", c]) for c in ("directions", "refusals", "losses", "hold-mavlink-upright", "reach", "hold-siyi-inverted", "hold-mavlink-inverted", "hold-siyi-upright")]
        runs += [(p, [f"R{p}", *a]) for p, a in REVIEW.items()]
        for label, c in runs:
            r = sh([str(O / c[0]), *c[1:]], 150)
            if r is None or r.returncode or '"fail"' in r.stdout: return label
    assert not link(), "link"
    assert test("controller.cpp") is None and test("stabiliser.cpp") is None and test("trajectory.cpp") is None, "baseline fails"
    for name, i, old, new in mine:
        path = M / "core" / name; text = path.read_text(); lines = text.split("\n"); lines[i] = new; path.write_text("\n".join(lines))
        units = ["stabiliser", "pointing"] if name.endswith(".h") else [name[:-4]]
        built = all(cc(M / f"core/{u}.cpp", f"v_{u}.o", V) for u in units) and (units[0] not in core or cc(M / f"core/{units[0]}.cpp", f"m_{units[0]}.o", N))
        verdict = "no-build" if not built or link() else test(name) or "SURVIVED"
        print("@" + json.dumps([name, i + 1, old.strip(), new.strip(), verdict]), flush=True); path.write_text(text)
        for u in units:
            shutil.rmtree("/nonexistent", ignore_errors=True); cc(M / f"core/{u}.cpp", f"v_{u}.o", V); units[0] in core and cc(M / f"core/{u}.cpp", f"m_{u}.o", N)
    shutil.rmtree(work)
if __name__ == "__main__":
    if sys.argv[1] == "list": t = mutants(); print(len(t)); [print(x[0], x[1] + 1, x[3].strip()) for x in t[::60]]
    else: main(int(sys.argv[1]), int(sys.argv[2]))
