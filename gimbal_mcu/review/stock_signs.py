"""Sign of every link in the chain, read from the original 0.4.9 code. Inputs are IMU register bytes and encoder SPI
words, outputs are timer compares. usage: stock_signs.py ABI.so"""
import ctypes as C, math, os, struct, sys
from pathlib import Path
E = Path(os.environ.get("GIMBAL_A8_EVIDENCE", Path.home() / "gimble/firmware/evidence")); sys.path.insert(0, str(E / "claude-control"))
from replay import Replay
B = 0x20000000
W = ("acc x", "acc y", "acc z", "gyro x", "gyro y", "gyro z")
def level(r): return list(r.to_raw((0, 0, 1), (0, 0, 0)))
def ticks(r, n, raw, counts):
    for _ in range(n): o = r.tick(raw=tuple(raw), counts=tuple(counts))
    return o
def seven(x): return [o for o in x]
def main(so):
    L = C.CDLL(so)
    print("raw word -> firmware accel/gyro axes, through the original SPI driver (chip registers 0x1d.. big endian)")
    for i, n in enumerate(W):
        r = Replay(spi=True); r.tick(); base = level(r); a = ticks(r, 80, base, r.aim); raw = list(base); raw[i] += 800 if i < 3 else 655
        acc0 = [r.f(x) for x in (0x95a4, 0x95a8, 0x95ac)]; b = ticks(r, 12, raw, r.aim); g = [r.f(x) for x in (0x95a4, 0x95a8, 0x95ac)]
        print(f"  {n}+: gyro X,Y,Z {[round(y - x, 3) for x, y in zip(acc0, g)]} attitude roll,pitch deg {b['roll'] - a['roll']:+.2f} {b['pitch'] - a['pitch']:+.2f}")
    print("encoder count +50 -> joint, and q voltage in CENTRE (state 2)")
    for i, n in enumerate(("yaw", "roll", "pitch")):
        r = Replay(spi=True); r.tick(); c = list(r.aim); c[i] += 50; o = ticks(r, 60, level(r), c)
        print(f"  {n} count+: joint {o['joint_' + n]:+.2f} deg, V {o['v_' + n]:+.3f}")
    print("gyro raw word + -> q voltage in states 0 and 1, upright and inverted")
    for mount in (1, 2):
        for cm in (0, 1):
            for i in range(3, 6):
                r = Replay(spi=True); r.tick(); base = list(r.to_raw((0, 0, 1 if mount == 1 else -1), (0, 0, 0)))
                r.u.mem_write(B + 0x1bd4, bytes([cm])); r.u.mem_write(B + 0x1b85, bytes([mount])); r.u.mem_write(B + 0x1b84, b"\0")
                a = ticks(r, 40, base, r.aim); raw = list(base); raw[i] += 655; b = ticks(r, 6, raw, r.aim)
                print(f"  mount {mount} state {cm} {W[i]}+: dV roll,pitch,yaw {[round(b[k] - a[k], 2) for k in ('v_roll', 'v_pitch', 'v_yaw')]}")
    r = Replay(); r.tick(); worst = bad = n = 0; turn = {k: [] for k in ("yaw", "roll", "pitch")}
    print("commutation: stock compares against drivers/commutation.cpp, and the field angle per count")
    import random; rnd = random.Random(5); last = {k: 0.0 for k in turn}
    for k in range(3000):
        c = [(x + d) % 4096 for x, d in zip(r.aim, (rnd.randrange(-180, 180) for _ in range(3)))]
        o = r.tick(raw=tuple(v + rnd.randrange(-9, 10) for v in level(r)), counts=tuple(c))
        for j, name in enumerate(("yaw", "roll", "pitch")):
            ccr = (C.c_uint16 * 3)(); L.s_commutate(C.c_uint16(c[j]), C.c_float(last[name]), ccr); got = o["ccr"][3 * j:3 * j + 3]
            d = max(abs(x - y) for x, y in zip(got, ccr)); worst = max(worst, d); bad += d > 0; n += 1
            if abs(last[name]) > .5:
                v = [600 - x for x in got]; field = math.atan2((v[1] - v[2]) * math.sqrt(3) / 2, v[0] - (v[1] + v[2]) / 2)
                turn[name].append(math.remainder(field - math.copysign(math.pi / 2, last[name]) + 8 * math.pi * (c[j] + 1) / 4096, 2 * math.pi))
            last[name] = o['v_' + name]  # the original drives the motors with the voltage of the tick before
    print(f"  {n} vectors, {bad} differ, by at most {worst} counts")
    for name, t in turn.items(): print(f"  {name}: field angle = -4 x count angle + 90 deg x sign(V), largest error {math.degrees(max(map(abs, t))):.2f} deg over {len(t)}")
main(sys.argv[1])
