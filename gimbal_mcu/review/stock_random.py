"""Random closed loop flights of stock 0.4.9 on the independent plant, with the new stabiliser on the same samples.
usage: stock_random.py ABI.so KIND SEED [SECONDS]   one JSON line. KIND: turned gentle fast steep aided knocks power start flip long"""
import ctypes as C, json, math, os, random, struct, sys
from pathlib import Path
E = Path(os.environ.get("GIMBAL_A8_EVIDENCE", Path.home() / "gimble/firmware/evidence")); sys.path.insert(0, str(E / "claude-control"))
from replay import Replay
D = math.pi / 180; B = 0x20000000
def main(so, kind, seed, seconds=8.0):
    rnd = random.Random(seed * 7919 + len(kind)); L = C.CDLL(so); L.s_new.restype = C.c_void_p
    r = Replay(); r.R = r._calc_rot(); f = lambda a, n: struct.unpack(f"<{n}f", bytes(r.u.mem_read(a, 4 * n)))
    fac = r.e.call(0x08023894) & 0xFFFFFFFF; trim = f(fac + 0x2CC, 3); long = r.u.mem_read(fac + 0x350, 1)[0] == 0xA5
    cols = [list(f(fac + o, 55)) + (list(f(fac + x, 10)) if long else []) for o, x in ((0x38, 0x2D8), (0x114, 0x300), (0x1F0, 0x328))]
    user = r.e.call(0x08023ECC) & 0xFFFFFFFF
    if r.u.mem_read(user + 1, 1)[0] == 0x8C: trim = tuple(a + b for a, b in zip(trim, f(user + 0x10, 3)))
    table = [c[i] for i in range(len(cols[0])) for c in cols]; cal = list(f(B + 0x9538, 6)) + [f(B + 0x1220, 1)[0], f(B + 0x1224, 1)[0]] + list(trim)
    inv = rnd.random() < .5 if kind not in ("flip", "turned") else False; aided = kind in ("aided", "turned")
    far = 4 if kind != "start" else 4.9
    joint = [rnd.uniform(-far, far) * D for _ in range(3)] if kind == "start" else [0, 0, 0]
    tilt = {"start": 18}.get(kind, 0); base0 = [rnd.uniform(-tilt, tilt), rnd.uniform(-tilt, tilt), rnd.uniform(-170, 170)]
    F = lambda n, v: (C.c_float * n)(*v); G = lambda n, v=None: (C.c_double * n)(*(v or [0] * n)); H = lambda n, v: (C.c_uint16 * n)(*v)
    s = C.c_void_p(L.s_new(H(3, (r.aim[1], r.aim[2], r.aim[0])), F(11, cal), F(len(table), table), len(cols[0]), int(inv), seed, G(3, [rnd.uniform(40, 160), rnd.uniform(80, 300), rnd.uniform(40, 160)]), G(3, joint)))
    if not s: raise SystemExit("config refused")
    amp, freq = {"gentle": (6, 4), "fast": (9, 14), "steep": (14, 2), "aided": (8, 3), "knocks": (3, 3), "power": (4, 4), "start": (3, 2), "flip": (0, 1), "turned": (0, 1), "long": (10, 3)}[kind]
    wave = [[(rnd.uniform(.2, 1) * amp / 2, rnd.uniform(.2, 1) * freq, rnd.uniform(0, 6.28)) for _ in range(2)] for _ in range(3)]
    drift = rnd.uniform(-25, 25) if kind in ("steep", "aided") else 0
    def base(t):
        a = min(max(t - 1.8, 0), 1); x = [b + a * sum(p * math.sin(w * t + q) for p, w, q in ws) for b, ws in zip(base0, wave)]; x[2] += drift * max(t - 2, 0) + (100 * min(max((t - 4) / 3, 0), 1) if kind == "turned" else 0); return [v * D for v in x]
    events = [(1.3, "mode", 0 if kind in ("flip", "turned") else rnd.randrange(2))]; t = 1.9
    if kind == "flip": events += [(1.5, "angle", 0, 120), (5, "push", 2, 650), (5.06, "push", 2, 0)]
    while t < seconds and kind not in ("flip", "turned"):
        k = rnd.choice({"knocks": ["push", "angle", "mode"], "power": ["power", "angle", "mode"]}.get(kind, ["angle", "speed", "mode", "angle"]))
        if k == "angle": events.append((t, k, rnd.uniform(-88, 10) if not inv else rnd.uniform(-60, 10), rnd.uniform(-100, 100)))
        elif k == "speed": events += [(t, k, rnd.randint(-100, 100), rnd.randint(-100, 100)), (t + rnd.uniform(.2, .7), k, 0, 0)]
        elif k == "mode": events.append((t, k, rnd.randrange(2)))
        elif k == "push": a = rnd.randrange(3); events += [(t, k, a, rnd.uniform(-1500, 1500)), (t + rnd.uniform(.02, .2), k, a, 0)]
        elif k == "power": events += [(t, k, 0), (t + rnd.uniform(.1, .6), k, 1)]
        t += rnd.uniform(.5, 2)
    events.sort(key=lambda e: e[0])
    q = F(3, (0, 0, 0)); push = G(3); phys, jt, truth, quat = G(6), G(3), G(3), F(4, (1, 0, 0, 0)); sent, sent_us, rate = quat, 0, F(2, (0, 0)); out, st = G(40), (C.c_int * 6)()
    worst = {}; seen = {}; first = None; es = [[0, 0, 0] for _ in range(3)]; prev = None; kept = [0] * 3; flip = []; mism = 0; railed = None; split = None
    def note(k, v, t, cm):
        if v > worst.get(k, (0,))[0]: worst[k] = (round(v, 6), round(t, 4), cm)
    for k in range(1, round(seconds * 4000) + 1):
        t = k / 4000; b = base(t); L.s_plant(s, q, G(6, b + [0, 0, 0]), push, phys, jt, quat, truth)
        while events and t >= events[0][0]:
            _, e, *v = events.pop(0)
            if e == "angle": r.set_angle(*v); L.s_command(s, C.c_float(v[0] * D), C.c_float(v[1] * D))
            elif e == "speed": r.set_speed(*v); rate = F(2, (v[0] / 100 * 75 * D, -v[1] / 100 * 75 * D))
            elif e == "mode": r.set_motion_mode(v[0])
            elif e == "push": push[v[0]] = v[1]
            else: r.motors(bool(v[0]))
        if aided and k % 80 == 1 and not (kind == "turned" and t > 9):
            r.u.mem_write(0x2000310C, struct.pack("<I6f", 0, *b, 0, 0, 0)); n = struct.unpack("<H", r.u.mem_read(0x2000029A, 2))[0]; r.u.mem_write(0x2000029A, struct.pack("<H", n + 1)); sent, sent_us = F(4, quat), k * 250
        motion = r.b(0x1B84); n = [round(r.aim[1] - jt[0] / D * 0 - math.degrees(jt[0]) * 4096 / 360) % 4096, round(r.aim[2] + math.degrees(jt[1]) * 4096 / 360) % 4096, round(r.aim[0] - math.degrees(jt[2]) * 4096 / 360) % 4096]
        raw = r.to_raw(tuple(phys[:3]), tuple(phys[3:])); o = r.tick(raw=raw, counts=(n[2], n[0], n[1]))
        L.s_step(s, C.c_uint64(k * 250), (C.c_int16 * 7)(*raw, r._t()), H(3, n), int(bool(o["enabled"])), motion, rate, sent, C.c_uint64(sent_us), out, st)
        if railed is None and max(map(abs, raw[3:])) > 32700: railed = round(t, 3)
        cm = o["control_mode"]; seen[cm] = seen.get(cm, 0) + 1; q = F(3, (o["v_roll"], o["v_pitch"], o["v_yaw"])); m = list(out); names = ("roll", "pitch", "yaw")
        if (kind == "flip" and t > 4.5 or kind == "turned" and t > 8) and k % 800 == 0: flip.append((round(t, 1), cm, st[0], round(math.degrees(truth[2] - b[2] * (kind == "flip"))), round(math.degrees(jt[2]))))
        if cm != st[0]:
            mism += 1
            if kind not in ("flip", "turned") and mism > 40 or cm not in (0, 1, 2, 4):
                first = dict(t=t, stock=cm, new=st[0], faults=st[2], att=st[3], joint=[round(x / D, 1) for x in jt], limited=st[5]); break
            prev = None; continue
        mism = 0
        if st[5] and kind != "turned" and "limited" not in worst: note("limited", 1, t, cm); first = first or dict(t=t, why="joint limit, deviation 12"); break
        wr = lambda x: abs(math.remainder(x, 360)); gimbal_lock = abs(o["roll"]) > 85
        if not gimbal_lock:
            for i, a in enumerate(names): e = wr(math.degrees(m[i]) - o[a]); note("att_deg", e, t, cm); split = split or (e > .03 and round(t, 3)) or None
        note("target_deg", max(abs(math.degrees(m[6]) - o["target_pitch"]), wr(math.degrees(m[7]) - o["target_yaw"])), t, cm)
        if cm in (0, 1):
            for i, a in enumerate(names):
                ae, ai, ao, re, ri, ro = m[10 + 6 * i:16 + 6 * i]; d = re - o[a + "_rate_err"]
                note("ang_out", abs(ao - o[a + "_ang_out"]), t, cm); note("rate_err", abs(d), t, cm); es[i][0] += 1; es[i][1] += d; es[i][2] += d * d
                di = ri - o[a + "_rate_int"]; note("int_v", abs(di), t, cm); sgn = -1 if i else 1
                sat = 4.99 if cm == 0 else 1.99
                if prev == cm and abs(q[i]) < sat and abs(m[3 + i]) < sat: note("q_less_int", abs(m[3 + i] - q[i] - sgn * di), t, cm)
                # the integral must move by the same law: the change in its difference is ki times the error difference
                if prev == cm and abs(ri) < (4.49 if cm == 0 else 1.99): note("int_law", abs(di - kept[i] - (.1 if cm == 0 else .05) * d), t, cm)
                kept[i] = di
        elif cm == 2: note("q_centre", max(abs(m[3 + i] - q[i]) for i in range(3)), t, cm)
        prev = cm
    print(json.dumps(dict(kind=kind, seed=seed, inverted=inv, ended=round(t, 3), stopped=first, states=seen, gyro_railed_at=railed, attitudes_part_at=split, faults=st[2], aided=st[4], mean_rate_err=[float(f"{a[1] / max(a[0], 1):.2g}") for a in es], rms_rate_err=[float(f"{math.sqrt(a[2] / max(a[0], 1)):.2g}") for a in es], worst=worst, **({"flip": flip} if flip else {}))))
main(sys.argv[1], sys.argv[2], int(sys.argv[3]), *(float(x) for x in sys.argv[4:]))
