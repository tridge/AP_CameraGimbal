// How far does each joint run before the drive is cut when its motor is reversed? Also with the camera already flying.
#include "rig.h"
int main() {
    for (int a = 0; a < 3; a++) for (double k : {20., 35., 50., 100., 200., 300., 400.}) for (double from : {-3., 3., -20., 15.}) {
        if ((a != 1 && k > 200) || (a == 1 && k < 50)) continue;
        Rig r; r.plant.gain[a] = k; r.plant.joint[a] = from * D; r.plant.flip[a] = -1; double at = NAN, far = 0; uint32_t f = 0;
        r.run(3, [&] { if (std::isnan(at) && r.out.fault_bits) at = r.plant.joint[a], f = r.out.fault_bits; if (r.t() < 1) far = std::fmax(far, fabs(r.plant.rate[a])); });
        char n[120]; snprintf(n, 120, "axis %d (roll, pitch, yaw) K %g from %g: fault %x, peak %.0f deg/s, moved", a, k, from, f, far / D); check(n, f && fabs(at / D - from) < 10, at / D - from);
    }
    return failures != 0;
}
